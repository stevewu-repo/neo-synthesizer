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

#include "neo/passes/hfn_buffer.hpp"

#include <algorithm>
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

struct SinkRef {
    size_t cell_idx = 0;
    std::string pin_name;
    uint32_t bit_idx = 0;
};

void replace_port_bit(SigSpec& sig, uint32_t bit_idx, const SigBit& new_bit) {
    if (sig.width() <= 1) {
        sig = SigSpec(new_bit);
        return;
    }
    auto bits = sig.to_bits();
    if (bit_idx < bits.size()) {
        bits[bit_idx] = new_bit;
    }
    SigSpec rebuilt;
    for (const auto& b : bits) rebuilt.append(SigSpec(b));
    sig = std::move(rebuilt);
}

/// Pick a compact data buffer cell (preferring non-clock BUF* over CKB*, around 25th-35th
/// percentile drive strength such as BUFFD2/BUFFD3/BUFFD4) to avoid area bloat.
const LibertyCell* pick_buffer_cell(const LibertyLibrary& lib) {
    std::vector<const LibertyCell*> data_bufs;
    std::vector<const LibertyCell*> all_bufs;
    for (const auto& c : lib.cells) {
        if (c.dont_use || c.is_sequential) continue;
        auto tt = c.comb_truth_table();
        if (!tt) continue;
        auto ins = c.comb_input_names();
        if (ins.size() == 1 && *tt == 0xAAAAu) {
            all_bufs.push_back(&c);
            if (c.name.rfind("CK", 0) != 0) data_bufs.push_back(&c);
        }
    }
    auto& bufs = !data_bufs.empty() ? data_bufs : all_bufs;
    if (bufs.empty()) return nullptr;
    std::sort(bufs.begin(), bufs.end(),
              [](const LibertyCell* a, const LibertyCell* b) { return a->area < b->area; });
    size_t idx = std::min(bufs.size() - 1, bufs.size() / 4);
    return bufs[idx];
}

const LibertyCell* pick_inv_cell(const LibertyLibrary& lib) {
    std::vector<const LibertyCell*> data_invs;
    std::vector<const LibertyCell*> all_invs;
    for (const auto& c : lib.cells) {
        if (c.dont_use || c.is_sequential) continue;
        auto tt = c.comb_truth_table();
        if (!tt) continue;
        auto ins = c.comb_input_names();
        if (ins.size() == 1 && *tt == 0x5555u) {
            all_invs.push_back(&c);
            if (c.name.rfind("CK", 0) != 0) data_invs.push_back(&c);
        }
    }
    auto& invs = !data_invs.empty() ? data_invs : all_invs;
    if (invs.empty()) return nullptr;
    std::sort(invs.begin(), invs.end(),
              [](const LibertyCell* a, const LibertyCell* b) { return a->area < b->area; });
    size_t idx = std::min(invs.size() - 1, invs.size() / 3);
    return invs[idx];
}

} // namespace

PassResult HfnBufferPass::run(ir::Design& design) {
    PassResult res;
    last_stats_ = {};
    for (auto& mod : design.modules) {
        run_on_module(mod, nullptr, res);
    }
    return res;
}

bool HfnBufferPass::run_on_module(ir::Module& mod,
                                  const sta::StaReport* precomputed_sta,
                                  PassResult& res) {
    const LibertyCell* buf_cell = pick_buffer_cell(lib_);
    const LibertyCell* inv_cell = pick_inv_cell(lib_);
    if (!buf_cell && !inv_cell) {
        res.warnings.push_back("hfn_buffer: no usable buffer or inverter cell in library");
        return false;
    }

    const uint32_t max_fo = std::max<uint32_t>(4, cfg_.max_fanout);
    bool mod_changed = false;

    // Optional slack/slew/load STA pass (or reuse precomputed STA from TimingOptPass!).
    std::vector<double> cell_slack;
    std::vector<double> cell_slew;
    std::vector<double> cell_load;
    double crit_slack_thresh = -1e9;
    double crit_load_slack_thresh = 0.05;
    if (precomputed_sta && precomputed_sta->ok) {
        cell_slack = precomputed_sta->cell_slack;
        cell_slew  = precomputed_sta->cell_slew;
        cell_load  = precomputed_sta->cell_load;
        // Any violating sink (slack <= 0.0 ns) is critical and must never be pushed behind
        // a 2-level non-critical trunk; when timing is met, protect tight sinks (<= 0.20 ns).
        crit_slack_thresh = (precomputed_sta->min_slack_ns < 0.0) ? 0.0 : 0.20;
        // Focus non-DRC heavy-load splitting on nets within 0.35 ns of WNS so tight clocks
        // don't insert thousands of extra buffers on mildly negative paths (DRC max_cap/max_trans
        // violations are always buffered unconditionally).
        constexpr double kCritLoadWindowNs = 0.35;
        crit_load_slack_thresh = std::min(0.05, precomputed_sta->min_slack_ns + kCritLoadWindowNs);
    } else if (cfg_.sta_cfg.has_value() && !cfg_.broadcast_only) {
        auto rep = sta::analyze(mod, lib_, *cfg_.sta_cfg);
        if (rep.ok) {
            cell_slack = std::move(rep.cell_slack);
            cell_slew  = std::move(rep.cell_slew);
            cell_load  = std::move(rep.cell_load);
            crit_slack_thresh = (rep.min_slack_ns < 0.0) ? 0.0 : 0.20;
            constexpr double kCritLoadWindowNs = 0.35;
            crit_load_slack_thresh = std::min(0.05, rep.min_slack_ns + kCritLoadWindowNs);
        }
    }

        // Collect all clock nets (nets feeding any Liberty pin with is_clock == true),
        // sinks per net, and driving cell index per net (for slew-driven filtering).
        std::unordered_set<BitKey, BitKeyHash> clock_nets;
        std::unordered_map<BitKey, std::vector<SinkRef>, BitKeyHash> sinks_by_net;
        std::unordered_map<BitKey, size_t, BitKeyHash> driver_by_net;

        for (size_t i = 0; i < mod.cells.size(); ++i) {
            const Cell& c = mod.cells[i];
            if (c.kind != CellKind::TargetCell && c.kind != CellKind::Instance) continue;
            const LibertyCell* lc = lib_.find_cell(c.type_name);
            if (!lc) continue;
            for (const auto& pin : lc->pins) {
                auto pit = c.ports.find(pin.name);
                if (pit == c.ports.end() || pit->second.empty()) continue;
                const auto bits = pit->second.to_bits();
                for (uint32_t bi = 0; bi < bits.size(); ++bi) {
                    const SigBit& sb = bits[bi];
                    if (!sb.is_wire()) continue;
                    BitKey bk{*sb.wire, sb.offset};
                    if (pin.direction == PinDir::Output) {
                        driver_by_net[bk] = i;
                    } else if (pin.direction == PinDir::Input) {
                        if (pin.is_clock) {
                            clock_nets.insert(bk);
                        } else {
                            sinks_by_net[bk].push_back(SinkRef{i, pin.name, bi});
                        }
                    }
                }
            }
        }

        auto emit_buf = [&](const SigBit& in_bit) -> SigBit {
            if (buf_cell) {
                auto ins = buf_cell->comb_input_names();
                const auto* outp = buf_cell->primary_output();
                WireId yw = mod.add_temp_wire("hfn", 1);
                mod.add_anon_cell("hfn_buf", CellKind::TargetCell,
                                  {{ins[0], SigSpec(in_bit)}, {outp->name, mod.wire_sig(yw)}},
                                  {}, buf_cell->name);
                ++last_stats_.buffers_inserted;
                return SigBit::from_wire(yw, 0);
            }
            // Fallback: 2x inverter pair
            auto ins = inv_cell->comb_input_names();
            const auto* outp = inv_cell->primary_output();
            WireId w1 = mod.add_temp_wire("hfn", 1);
            WireId w2 = mod.add_temp_wire("hfn", 1);
            mod.add_anon_cell("hfn_inv", CellKind::TargetCell,
                              {{ins[0], SigSpec(in_bit)}, {outp->name, mod.wire_sig(w1)}},
                              {}, inv_cell->name);
            mod.add_anon_cell("hfn_inv", CellKind::TargetCell,
                              {{ins[0], mod.wire_sig(w1)}, {outp->name, mod.wire_sig(w2)}},
                              {}, inv_cell->name);
            last_stats_.buffers_inserted += 2;
            return SigBit::from_wire(w2, 0);
        };

        // Collect primary input bits (optionally skipped since block inputs have external drivers).
        std::unordered_set<BitKey, BitKeyHash> pi_nets;
        if (cfg_.skip_primary_inputs) {
            for (const auto& w : mod.wires) {
                if (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) {
                    for (uint32_t b = 0; b < w.width; ++b) pi_nets.insert(BitKey{w.id, b});
                }
            }
        }

        // Snapshot nets requiring buffering so mutating mod.cells is completely safe.
        struct HighFanoutNet {
            BitKey net;
            std::vector<SinkRef> sinks;
        };
        std::vector<HighFanoutNet> targets;

        const bool use_slew_mode = cfg_.slew_driven && !cell_slew.empty();
        const uint32_t hard_fo   = std::max<uint32_t>(max_fo, cfg_.hard_max_fanout);
        const double slew_limit  = (cfg_.max_transition_ns > 0.0) ? cfg_.max_transition_ns : 0.30;
        const double load_limit  = (cfg_.crit_load_pf > 0.0) ? cfg_.crit_load_pf : 0.030;

        for (auto& [bk, sinks] : sinks_by_net) {
            if (cfg_.skip_clock_nets && clock_nets.contains(bk)) continue;
            if (cfg_.skip_primary_inputs && pi_nets.contains(bk)) continue;
            const uint32_t fo = static_cast<uint32_t>(sinks.size());
            last_stats_.max_fanout_before = std::max(last_stats_.max_fanout_before, fo);

            bool need_buf = false;
            // Helper: detect pure 1-input non-inverting buffers (0xAAAA) so we never stack a
            // degenerate 1-child BUF -> BUF pass-through onto an existing buffer driver.
            auto is_pure_buf_cell = [](const LibertyCell* lc) -> bool {
                if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro) return false;
                auto ins = lc->comb_input_names();
                if (ins.size() != 1) return false;
                auto tt = lc->comb_truth_table();
                return tt.has_value() && *tt == 0xAAAAu;
            };

            if (cfg_.slew_driven && cfg_.broadcast_only) {
                // Pre-sizing broadcast-only mode: split only extreme broadcast nets (e.g. fo > 256)
                // and leave all normal nets for driver sizing + post-sizing slew/cap buffering!
                need_buf = (fo > hard_fo);
            } else if (use_slew_mode) {
                if (fo > hard_fo) {
                    need_buf = true;
                } else if (fo >= 2u) {
                    auto dit = driver_by_net.find(bk);
                    if (dit != driver_by_net.end() && dit->second < cell_slew.size()) {
                        const double drv_slew  = cell_slew[dit->second];
                        const double drv_slack = (dit->second < cell_slack.size())
                                                     ? cell_slack[dit->second]
                                                     : 1e9;
                        const double drv_load  = (dit->second < cell_load.size())
                                                     ? cell_load[dit->second]
                                                     : 0.0;
                        double drv_max_cap = 0.0;
                        bool drv_is_buf = false;
                        if (dit->second < mod.cells.size()) {
                            if (const LibertyCell* dlc = lib_.find_cell(mod.cells[dit->second].type_name)) {
                                drv_max_cap = dlc->max_output_capacitance();
                                drv_is_buf  = is_pure_buf_cell(dlc);
                            }
                        }
                        // Count existing pure-buffer sinks so we never iteratively wrap an
                        // already-buffered net in a second serial BUF -> BUF stage unless it
                        // strictly violates DRC max_capacitance or max_transition.
                        uint32_t buf_sink_cnt = 0;
                        for (const auto& sr : sinks) {
                            if (sr.cell_idx < mod.cells.size()) {
                                if (is_pure_buf_cell(lib_.find_cell(mod.cells[sr.cell_idx].type_name))) {
                                    ++buf_sink_cnt;
                                }
                            }
                        }
                        const bool already_buf_tree = (buf_sink_cnt * 2u >= fo);
                        // Require either meaningful slew degradation (>= 60 ps) or heavy load
                        // (>= 1.5x load_limit) before adding a buffer stage on a critical net so
                        // crisp X4 drivers on 45-65 fF don't lose timing to an extra buffer stage.
                        constexpr double kCritLoadMinSlewNs  = 0.060;
                        constexpr double kCritLoadHeavyMult  = 1.5;
                        // Extreme-load ceiling (2x crit_load_pf = 90 fF) on any tight/violating net
                        // catches high-fanout flops and X4/X16 drivers (e.g. 99-126 fF nets) that
                        // satisfy max_cap and slew_limit yet incur 100-350 ps wire+drive delay
                        // while falling outside the narrow top `crit_load_slack_thresh` window.
                        constexpr double kExtremeLoadMult    = 2.0;
                        constexpr double kExtremeLoadSlackNs = 0.05;
                        // Never wrap a <=3 fanout net already driven by a pure buffer with another
                        // single buffer stage (let driver sizing upsize the existing buffer instead).
                        if (drv_is_buf && fo < 4u) {
                            need_buf = false;
                        } else if ((drv_max_cap > 0.0 && drv_load > drv_max_cap) ||
                                   (fo >= 4u && drv_slew > slew_limit)) {
                            need_buf = true;
                        } else if (!already_buf_tree &&
                                   ((fo >= 6u && drv_slack < crit_load_slack_thresh &&
                                     drv_load > load_limit &&
                                     (drv_slew > kCritLoadMinSlewNs ||
                                      drv_load > load_limit * kCritLoadHeavyMult)) ||
                                    (fo >= 8u && drv_slack < kExtremeLoadSlackNs &&
                                     drv_load > load_limit * kExtremeLoadMult))) {
                            need_buf = true;
                        }
                    }
                }
            } else {
                need_buf = (fo > max_fo);
            }

            if (need_buf) {
                targets.push_back(HighFanoutNet{bk, std::move(sinks)});
            } else {
                last_stats_.max_fanout_after = std::max(last_stats_.max_fanout_after, fo);
            }
        }

        // Build a slack-aware balanced k-ary buffer tree for each high-fanout net.
        const std::string in_pin_name =
            buf_cell ? buf_cell->comb_input_names()[0] : inv_cell->comb_input_names()[0];
        const size_t max_direct_crit = std::max<size_t>(2u, std::min<size_t>(6u, max_fo / 4u));
        // Slew-mode chunk floors: cap non-critical min chunk at min(6, ceil(fo/2)) so small
        // heavy-cap nets (fo=4..12) split cleanly into 2 balanced branches (avoiding extra 3-way
        // buffer bloat) while >= 2 branches are always guaranteed, and cap critical leaf buffers
        // at <= 8 sinks (keeps per-buffer load <= ~25 fF < crit_load_pf = 30 fF).
        constexpr size_t kSlewMinLeafChunk = 6u;
        constexpr size_t kSlewMaxCritLeaf  = 8u;

        for (auto& hfn : targets) {
            const size_t bufs_before = last_stats_.buffers_inserted;
            const SigBit root_sig = SigBit::from_wire(hfn.net.wire, hfn.net.offset);
            const size_t eff_min_leaf = std::min<size_t>(
                kSlewMinLeafChunk, std::max<size_t>(2u, (hfn.sinks.size() + 1u) / 2u));
            const size_t leaf_chunk =
                use_slew_mode
                    ? std::clamp<size_t>((hfn.sinks.size() + 2u) / 3u,
                                         eff_min_leaf, static_cast<size_t>(max_fo))
                    : static_cast<size_t>(max_fo);

            // When STA slack is available, sort sinks by ascending slack (most critical first).
            // - If only a few sinks (<= max_direct_crit) are critical AND non-critical sinks exist,
            //   keep the critical sinks directly on the root driver (0 buffer stages) and isolate
            //   all non-critical sinks behind 1 trunk.
            // - If many sinks (or ALL sinks on a heavy-load net) are critical, split them across
            //   >= 2 shallow 1-level critical leaf buffers directly on root so critical paths
            //   NEVER stack serial BUF_X2 -> BUF_X2 -> BUF_X2 chains across DRC iterations!
            size_t crit_cnt = 0;
            if (!cell_slack.empty()) {
                std::sort(hfn.sinks.begin(), hfn.sinks.end(), [&](const SinkRef& a, const SinkRef& b) {
                    const double sa = (a.cell_idx < cell_slack.size()) ? cell_slack[a.cell_idx] : 1e9;
                    const double sb = (b.cell_idx < cell_slack.size()) ? cell_slack[b.cell_idx] : 1e9;
                    return sa < sb;
                });
                for (size_t k = 0; k < hfn.sinks.size(); ++k) {
                    const size_t ci = hfn.sinks[k].cell_idx;
                    const double sl = (ci < cell_slack.size()) ? cell_slack[ci] : 1e9;
                    if (sl <= crit_slack_thresh) ++crit_cnt;
                    else break;
                }
            }

            size_t direct_cnt = 0;
            std::vector<size_t> crit_buf_cells;
            size_t noncrit_start = 0;

            if (crit_cnt > 0 && crit_cnt <= max_direct_crit && crit_cnt < hfn.sinks.size()) {
                // Keep all critical sinks directly on root (0 extra buffer stages) and isolate
                // the remaining non-critical sinks behind leaf/trunk buffers.
                direct_cnt    = crit_cnt;
                noncrit_start = crit_cnt;
            } else if (crit_cnt > max_direct_crit ||
                       (crit_cnt > 0 && crit_cnt == hfn.sinks.size() && hfn.sinks.size() >= 4u)) {
                // If the top 1..4 worst-slack sinks (e.g. a downstream inverter/control gate
                // driving another high-fanout stage) are strictly more critical than the bulk
                // of the parallel critical bus, keep them directly on the root driver (0 stages)!
                const size_t ref_idx = std::min<size_t>(crit_cnt - 1u, 4u);
                const size_t ref_ci  = hfn.sinks[ref_idx].cell_idx;
                const double ref_sl  = (ref_ci < cell_slack.size()) ? cell_slack[ref_ci] : 1e9;
                const size_t max_vip = std::min<size_t>(4u, max_direct_crit);
                while (direct_cnt < max_vip) {
                    const size_t ci = hfn.sinks[direct_cnt].cell_idx;
                    const double sl = (ci < cell_slack.size()) ? cell_slack[ci] : 1e9;
                    if (sl + 0.04 < ref_sl) ++direct_cnt;
                    else break;
                }

                // Remaining critical bus sinks get dedicated 1-level parallel buffers directly
                // driven by the root (only 1 HFN stage, never 2!). In slew-driven mode, cap
                // chunk size at <= min(8, ceil(rem_crit/2)) so 7..16 critical sinks split into
                // >= 2 parallel leaf buffers instead of 1 overloaded buffer that re-triggers!
                const size_t rem_crit = crit_cnt - direct_cnt;
                const size_t avail_root =
                    (max_fo > direct_cnt + 2u) ? (max_fo - direct_cnt - 1u) : 1u;
                const size_t min_crit_chunk =
                    use_slew_mode
                        ? std::min<size_t>(kSlewMaxCritLeaf,
                                           std::max<size_t>(2u, (rem_crit + 1u) / 2u))
                        : 16u;
                const size_t crit_chunk = std::max<size_t>(
                    min_crit_chunk, (rem_crit + avail_root - 1u) / avail_root);
                for (size_t off = direct_cnt; off < crit_cnt; off += crit_chunk) {
                    size_t end = std::min(off + crit_chunk, crit_cnt);
                    size_t new_cell_idx = mod.cells.size();
                    SigBit out_sig = emit_buf(root_sig);
                    crit_buf_cells.push_back(new_cell_idx);
                    for (size_t k = off; k < end; ++k) {
                        const auto& sr = hfn.sinks[k];
                        replace_port_bit(mod.cells[sr.cell_idx].ports[sr.pin_name], sr.bit_idx, out_sig);
                    }
                }
                noncrit_start = crit_cnt;
            }

            // Partition remaining non-critical sinks [noncrit_start .. size) into leaf buffers.
            std::vector<size_t> cur_buf_cells;
            for (size_t off = noncrit_start; off < hfn.sinks.size(); off += leaf_chunk) {
                size_t end = std::min(off + leaf_chunk, hfn.sinks.size());
                size_t new_cell_idx = mod.cells.size();
                SigBit out_sig = emit_buf(root_sig);
                cur_buf_cells.push_back(new_cell_idx);
                for (size_t k = off; k < end; ++k) {
                    const auto& sr = hfn.sinks[k];
                    replace_port_bit(mod.cells[sr.cell_idx].ports[sr.pin_name], sr.bit_idx, out_sig);
                }
            }

            // Isolate non-critical leaf buffers behind a trunk buffer whenever critical sinks
            // or critical buffers are present on the root net!
            // Optimization: when the non-critical tree has exact depth 2 (1 trunk driving <= max_fo
            // leaf buffers) and INV is smaller than BUF, convert both layers to INV -> INV
            // (exact double inversion = identity, 33% smaller area and faster transition!).
            const size_t used_root_slots = direct_cnt + crit_buf_cells.size();
            const size_t root_buf_cap =
                (used_root_slots > 0)
                    ? 1u
                    : static_cast<size_t>(max_fo);
            const bool can_use_2lvl_inv =
                buf_cell && inv_cell && (inv_cell->area + 1e-6 < buf_cell->area) &&
                (cur_buf_cells.size() > root_buf_cap) &&
                (cur_buf_cells.size() <= static_cast<size_t>(max_fo));
            if (can_use_2lvl_inv) {
                const auto inv_ins = inv_cell->comb_input_names();
                const auto* inv_out = inv_cell->primary_output();
                const auto buf_ins = buf_cell->comb_input_names();
                const auto* buf_out = buf_cell->primary_output();
                WireId trunk_w = mod.add_temp_wire("hfn", 1);
                mod.add_anon_cell("hfn_inv", CellKind::TargetCell,
                                  {{inv_ins[0], SigSpec(root_sig)}, {inv_out->name, mod.wire_sig(trunk_w)}},
                                  {}, inv_cell->name);
                ++last_stats_.buffers_inserted;
                SigBit trunk_sig = SigBit::from_wire(trunk_w, 0);
                for (size_t leaf_cid : cur_buf_cells) {
                    Cell& lc = mod.cells[leaf_cid];
                    SigSpec out_s = lc.ports.at(buf_out->name);
                    lc.type_name = inv_cell->name;
                    lc.ports.clear();
                    lc.ports[inv_ins[0]]  = SigSpec(trunk_sig);
                    lc.ports[inv_out->name] = out_s;
                }
                cur_buf_cells = {mod.cells.size() - 1};
            } else {
                while (cur_buf_cells.size() > root_buf_cap) {
                    std::vector<size_t> next_level;
                    const size_t chunk = (cur_buf_cells.size() <= max_fo && root_buf_cap == 1u)
                                             ? cur_buf_cells.size()
                                             : static_cast<size_t>(max_fo);
                    for (size_t off = 0; off < cur_buf_cells.size(); off += chunk) {
                        size_t end = std::min(off + chunk, cur_buf_cells.size());
                        size_t parent_idx = mod.cells.size();
                        SigBit parent_out = emit_buf(root_sig);
                        next_level.push_back(parent_idx);
                        for (size_t k = off; k < end; ++k) {
                            mod.cells[cur_buf_cells[k]].ports[in_pin_name] = SigSpec(parent_out);
                        }
                    }
                    cur_buf_cells = std::move(next_level);
                }
            }

            if (last_stats_.buffers_inserted > bufs_before) {
                ++last_stats_.nets_buffered;
                res.changed = true;
                mod_changed = true;
            }
            const uint32_t root_final_fo =
                static_cast<uint32_t>(direct_cnt + crit_buf_cells.size() + cur_buf_cells.size());
            last_stats_.max_fanout_after = std::max(
                last_stats_.max_fanout_after,
                std::max(root_final_fo,
                         std::min<uint32_t>(max_fo, static_cast<uint32_t>(hfn.sinks.size() - direct_cnt))));
        }

    if (mod_changed) {
        mod.rebuild_indices();
    }
    return mod_changed;
}

} // namespace neo::passes
