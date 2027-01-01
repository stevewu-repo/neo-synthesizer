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

#include "neo/ir/design.hpp"
#include "neo/tech/liberty.hpp"

#include <map>
#include <string>
#include <vector>

namespace neo::formal {

enum class EquivStatus : uint8_t {
    Equivalent,
    NotEquivalent,
    Error,
};

struct OutputMismatch {
    std::string signal_name;
    uint32_t bit_index = 0;
    bool is_dff_next_state = false;
    bool gold_val = false;
    bool gate_val = false;
};

struct Counterexample {
    /// Primary input / pseudo-primary input (DFF Q) assignments: "name[bit]" -> bool
    std::map<std::string, bool> inputs;
    std::vector<OutputMismatch> mismatches;

    std::string to_string() const;
};

struct EquivResult {
    EquivStatus status = EquivStatus::Error;
    Counterexample counterexample;
    uint32_t num_sat_vars = 0;
    uint32_t num_sat_clauses = 0;
    uint32_t checked_output_bits = 0;
    uint32_t checked_dff_bits = 0;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};

/// SAT-based Combinational Equivalence Checking (CEC) with flip-flop cutpoints.
/// Supports generic 1-bit gates and (when `lib != nullptr`) Liberty-mapped ASIC TargetCells.
/// Ties primary inputs and matching DFF Q outputs together, then proves via
/// Tseitin CNF + SAT that all primary outputs and DFF next-state (D) bits agree
/// across all 2^N input combinations.
EquivResult check_equiv(const ir::Module& gold,
                        const ir::Module& gate,
                        const tech::LibertyLibrary* lib = nullptr);

/// Convenience wrapper comparing the top modules of two Designs.
EquivResult check_equiv(const ir::Design& gold,
                        const ir::Design& gate,
                        const tech::LibertyLibrary* lib = nullptr);

} // namespace neo::formal
