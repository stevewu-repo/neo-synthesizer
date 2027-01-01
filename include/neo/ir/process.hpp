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

#include "neo/ir/sigspec.hpp"
#include "neo/ir/types.hpp"

#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace neo::ir {

struct ProcAssign {
    SigSpec lhs;
    SigSpec rhs;
};

struct ProcSwitch;

using ProcStmt = std::variant<ProcAssign, std::unique_ptr<ProcSwitch>>;

struct ProcCase {
    /// Empty compare vector denotes the default branch.
    std::vector<SigSpec> compare;
    std::vector<ProcStmt> body;

    ProcCase() = default;
    ProcCase(const ProcCase& other);
    ProcCase& operator=(const ProcCase& other);
    ProcCase(ProcCase&&) noexcept = default;
    ProcCase& operator=(ProcCase&&) noexcept = default;

    bool is_default() const { return compare.empty(); }
};

struct ProcSwitch {
    SigSpec cond;
    std::vector<ProcCase> cases;

    ProcSwitch() = default;
    ProcSwitch(const ProcSwitch& other) = default;
    ProcSwitch& operator=(const ProcSwitch& other) = default;
    ProcSwitch(ProcSwitch&&) noexcept = default;
    ProcSwitch& operator=(ProcSwitch&&) noexcept = default;
};

enum class SyncKind : uint8_t {
    Always,  // combinational (always_comb / always @*)
    Posedge, // @(posedge sig)
    Negedge, // @(negedge sig)
    High,    // level-sensitive active-high
    Low,     // level-sensitive active-low
};

const char* sync_kind_name(SyncKind kind);

struct ProcSync {
    SyncKind kind = SyncKind::Always;
    SigSpec signal; // empty for SyncKind::Always
    std::vector<ProcAssign> actions;
};

/// Behavioral process representing an always_comb / always_ff block prior to
/// lowering into structural MUX + DFF cells.
struct Process {
    std::string name;
    std::vector<ProcStmt> root_body;
    std::vector<ProcSync> syncs;
    SourceLoc loc;

    Process() = default;
    Process(const Process& other);
    Process& operator=(const Process& other);
    Process(Process&&) noexcept = default;
    Process& operator=(Process&&) noexcept = default;
};

} // namespace neo::ir
