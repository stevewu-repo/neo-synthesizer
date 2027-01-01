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

#include "neo/passes/pass.hpp"

#include <cstdint>

namespace neo::passes {

struct ExtractFaStats {
    uint32_t extracted_fas = 0;
    uint32_t extracted_has = 0;
};

/// Structural Full-Adder ($_FA_) and Half-Adder ($_HA_) extraction pass.
/// Runs on generic 1-bit gate netlists right after `bitblast` + `opt_clean`,
/// BEFORE AIG balancing, preserving Wallace-tree / compressor / ripple-adder
/// boundaries so `TechmapPass` can map them 1-to-1 onto foundry FA1 / HA1 cells.
class ExtractFaPass final : public IPass {
public:
    std::string_view name() const override { return "extract_fa"; }
    PassResult run(ir::Design& design) override;

    const ExtractFaStats& last_stats() const { return last_stats_; }

private:
    ExtractFaStats last_stats_;
};

} // namespace neo::passes
