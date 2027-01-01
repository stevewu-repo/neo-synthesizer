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

#include <ostream>
#include <string>

namespace neo::formal {

/// Emit a self-contained SMT-LIB2 (QF_BV) equivalence proof script comparing
/// `gold` (word-level RTL IR or generic gates) against `gate` (generic 1-bit gates
/// or optimized netlist).
///
/// Running `z3 proof.smt2` or `bitwuzla proof.smt2`:
///   - `unsat` => formally proven equivalent across all input / DFF state combinations.
///   - `sat`   => non-equivalent (with counterexample values via `get-value`).
bool write_smt2_equiv(std::ostream& os,
                      const ir::Module& gold,
                      const ir::Module& gate,
                      std::string* error_out = nullptr);

std::string to_smt2_equiv(const ir::Module& gold,
                          const ir::Module& gate,
                          std::string* error_out = nullptr);

} // namespace neo::formal
