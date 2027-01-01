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

#include <cstdint>
#include <memory>
#include <vector>

namespace neo::formal {

enum class SatStatus : uint8_t {
    Sat,
    Unsat,
    Unknown,
};

/// DIMACS-style literal: variable v >= 1 is +v (positive) or -v (negative).
using Lit = int32_t;

/// Pluggable SAT solver interface (implemented by built-in CDCL solver today,
/// and ready to wrap CaDiCaL / Kissat later without touching CEC code).
class ISatSolver {
public:
    virtual ~ISatSolver() = default;

    /// Allocate a fresh boolean variable (returns 1-based variable ID).
    virtual Lit new_var() = 0;

    /// Add a clause (disjunction of DIMACS literals).
    virtual void add_clause(const std::vector<Lit>& lits) = 0;

    /// Solve under optional unit assumptions and optional conflict limit (0 = unlimited).
    virtual SatStatus solve(const std::vector<Lit>& assumptions = {},
                            uint64_t max_conflicts = 0) = 0;

    /// Query truth value of a 1-based variable after SatStatus::Sat.
    virtual bool model_value(Lit var) const = 0;

    virtual uint32_t num_vars() const = 0;
    virtual uint32_t num_clauses() const = 0;
};

/// Create the built-in zero-dependency CDCL SAT solver (2-WL + 1-UIP + VSIDS).
std::unique_ptr<ISatSolver> make_cdcl_solver();

} // namespace neo::formal
