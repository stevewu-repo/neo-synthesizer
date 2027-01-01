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

#include "neo/aig/aig_opt.hpp"
#include "neo/passes/pass.hpp"

namespace neo::passes {

/// Extracts combinational 1-bit gate cones into an AIG, runs structural hashing,
/// arrival-aware tree balancing, 4-cut rewriting, and SAT sweeping (FRAIG),
/// then writes the optimized graph back to generic 1-bit gates.
class AigOptPass final : public IPass {
public:
    explicit AigOptPass(aig::AigOptConfig cfg = {}) : cfg_(cfg) {}

    std::string_view name() const override { return "aig_opt"; }
    PassResult run(ir::Design& design) override;

    const aig::AigOptStats& last_stats() const { return last_stats_; }

private:
    aig::AigOptConfig cfg_;
    aig::AigOptStats last_stats_;
};

} // namespace neo::passes
