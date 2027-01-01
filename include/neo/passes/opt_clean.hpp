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

#include "neo/formal/guidance.hpp"
#include "neo/passes/pass.hpp"

#include <cstdint>

namespace neo::passes {

struct OptCleanConfig {
    /// When true, remove flip-flops whose next-state (and async reset, if any) is provably
    /// constant 0/1 and propagate those constants through downstream combinational cones
    /// (Synopsys DC OPT-1206).
    bool sweep_const_dffs = false;

    /// When true, perform bit-level combinational CSE and merge provably equivalent /
    /// duplicate flip-flops (Synopsys DC OPT-1215), recording Formality `guide_reg_merging`
    /// guidance when a GuidanceLog is attached.
    bool merge_equiv_dffs = false;

    /// When true (during pre-bitblast `opt_clean_rtl` in `compile_ultra`), perform word-level
    /// structural CSE (deduplicating identical Add/Sub/Mul/Cmp/Shift/Mux cells), datapath
    /// resource sharing (`Mux(Op(a,b), Op(c,d), s) -> Op(Mux(a,c,s), Mux(b,d,s))`), and
    /// nested wide-bus Mux collapsing before bit-blasting.
    bool word_level_share = false;
};

struct OptCleanStats {
    uint32_t const_dffs_removed    = 0;
    uint32_t merged_dffs_removed   = 0;
    uint32_t unloaded_dffs_removed = 0;
    uint32_t word_cse_merged       = 0;
    uint32_t word_mux_shared       = 0;
    uint32_t word_mux_collapsed    = 0;
};

/// Constant propagation/folding for basic gates & muxes, optional sequential constant
/// propagation, plus dead cell elimination.
class OptCleanPass final : public IPass {
public:
    explicit OptCleanPass(OptCleanConfig cfg = {}, formal::GuidanceLog* guidance = nullptr)
        : cfg_(cfg), guidance_(guidance) {}

    std::string_view name() const override { return "opt_clean"; }
    PassResult run(ir::Design& design) override;

    const OptCleanStats& last_stats() const { return last_stats_; }

private:
    OptCleanConfig cfg_;
    formal::GuidanceLog* guidance_ = nullptr;
    OptCleanStats last_stats_;
};

} // namespace neo::passes
