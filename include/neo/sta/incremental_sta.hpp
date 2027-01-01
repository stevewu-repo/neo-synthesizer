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

#include "neo/sta/sta.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace neo::sta {

/// Persistent Incremental Static Timing Analysis engine.
///
/// Caches net topology, canonical wire aliasing, pin loads, topological ranks,
/// and Rise/Fall Arrival (AT), Slew, and Required Time (RT) maps so that
/// resizing or VT-swapping a cell updates only its dirty fanout/fanin cone
/// rather than re-running full-chip topological STA.
class IncrementalSta {
public:
    IncrementalSta(const ir::Module& mod,
                   const tech::LibertyLibrary& lib,
                   const StaConfig& cfg = {});

    /// Incrementally update timing after changing cell `cid`'s Liberty cell type
    /// (e.g. gate sizing or multi-Vt swap). Updates input-net load caps, runs
    /// dirty-cone forward AT/slew propagation, refreshes touched endpoints, and
    /// runs dirty-cone backward RT/slack propagation.
    void update_cell_type(ir::CellId cid, const std::string& new_type_name);

    /// Global summary metrics (always up to date after construction or update_cell_type).
    double min_slack_ns() const { return min_slack_ns_; }
    double wns_ns() const { return min_slack_ns_ < 0.0 ? min_slack_ns_ : 0.0; }
    double tns_ns() const { return tns_ns_; }
    uint32_t violating_endpoints() const { return violating_endpoints_; }
    uint32_t total_endpoints() const { return static_cast<uint32_t>(endpoints_.size()); }

    /// Per-cell timing queries.
    double cell_slack(ir::CellId cid) const;
    double cell_arrival(ir::CellId cid) const;

    /// Diagnostics for the most recent incremental update.
    uint32_t last_forward_visited() const { return last_fwd_visited_; }
    uint32_t last_backward_visited() const { return last_bwd_visited_; }

private:
    struct BitKey {
        ir::WireId wire = 0;
        uint32_t offset = 0;
        bool operator==(const BitKey&) const = default;
    };
    struct BitKeyHash {
        size_t operator()(const BitKey& k) const {
            return (static_cast<size_t>(k.wire) << 16) ^ static_cast<size_t>(k.offset);
        }
    };
    using Rf2 = std::array<double, 2>;

    struct EndpointRec {
        BitKey bit;
        std::string name;
        std::string ex_target;
        bool is_port       = false;
        ir::CellId seq_cid = ir::kInvalidId;
        std::string dpin;
        double out_delay   = 0.0;
        double pin_cap     = 0.0;
        double slack_ns    = 0.0;
        Rf2 req            = {1e30, 1e30};
    };

    BitKey resolve(BitKey k) const;
    double get_wire_cap(const BitKey& bk) const;
    double get_sink_wire_delay(const BitKey& bk, double sink_pin_cap) const;
    double degrade_slew(double in_slew, double wire_delay) const;
    bool eval_comb_cell_forward(ir::CellId cid, std::vector<BitKey>& changed_bits);
    bool eval_seq_cell_forward(ir::CellId cid, std::vector<BitKey>& changed_bits);
    bool eval_endpoint(size_t ep_idx);
    void refresh_global_summary();
    void eval_cell_backward_slack(ir::CellId cid);

    const ir::Module* mod_ = nullptr;
    const tech::LibertyLibrary* lib_ = nullptr;
    StaConfig cfg_;
    const TimingConstraints* sdc_ = nullptr;
    const tech::WireLoadModel* active_wlm_ = nullptr;
    tech::WireTreeType tree_type_ = tech::WireTreeType::Balanced;

    double eff_period_ = 1.0;
    double eff_unc_ = 0.0;
    double eff_clk_slew_ = 0.02;

    std::unordered_map<std::string, const tech::LibertyCell*> lib_map_;
    std::vector<const tech::LibertyCell*> lcells_;
    std::unordered_map<BitKey, BitKey, BitKeyHash> alias_parent_;
    std::unordered_map<BitKey, double, BitKeyHash> load_cap_;
    std::unordered_map<BitKey, uint32_t, BitKeyHash> fanout_cnt_;
    std::unordered_map<BitKey, ir::CellId, BitKeyHash> bit_driver_;
    std::unordered_map<BitKey, std::vector<ir::CellId>, BitKeyHash> bit_sinks_;
    std::unordered_map<BitKey, std::vector<size_t>, BitKeyHash> bit_to_endpoints_;

    std::vector<uint32_t> topo_level_;
    std::vector<ir::CellId> topo_order_;
    std::vector<bool> is_comb_;

    std::unordered_map<BitKey, Rf2, BitKeyHash> arrival_;
    std::unordered_map<BitKey, Rf2, BitKeyHash> slew_;
    std::unordered_map<BitKey, Rf2, BitKeyHash> required_;

    std::vector<EndpointRec> endpoints_;
    std::vector<double> cell_slack_;
    std::vector<double> cell_arrival_;

    double min_slack_ns_ = 0.0;
    double tns_ns_ = 0.0;
    uint32_t violating_endpoints_ = 0;
    uint32_t last_fwd_visited_ = 0;
    uint32_t last_bwd_visited_ = 0;
};

} // namespace neo::sta
