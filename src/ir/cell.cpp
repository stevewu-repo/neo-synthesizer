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

#include "neo/ir/cell.hpp"
#include "neo/ir/process.hpp"

namespace neo::ir {

const char* cell_kind_name(CellKind kind) {
    switch (kind) {
        case CellKind::Not:        return "$not";
        case CellKind::And:        return "$and";
        case CellKind::Or:         return "$or";
        case CellKind::Xor:        return "$xor";
        case CellKind::ReduceAnd:  return "$reduce_and";
        case CellKind::ReduceOr:   return "$reduce_or";
        case CellKind::ReduceXor:  return "$reduce_xor";
        case CellKind::LogicNot:   return "$logic_not";
        case CellKind::Add:        return "$add";
        case CellKind::Sub:        return "$sub";
        case CellKind::Mul:        return "$mul";
        case CellKind::Shl:        return "$shl";
        case CellKind::Shr:        return "$shr";
        case CellKind::Ashr:       return "$ashr";
        case CellKind::Eq:         return "$eq";
        case CellKind::Ne:         return "$ne";
        case CellKind::Lt:         return "$lt";
        case CellKind::Le:         return "$le";
        case CellKind::Gt:         return "$gt";
        case CellKind::Ge:         return "$ge";
        case CellKind::Mux:        return "$mux";
        case CellKind::Pmux:       return "$pmux";
        case CellKind::DynMux:     return "$dynmux";
        case CellKind::Dff:        return "$dff";
        case CellKind::Sdff:       return "$sdff";
        case CellKind::Adff:       return "$adff";
        case CellKind::Dlatch:     return "$dlatch";
        case CellKind::GNot:       return "$_NOT_";
        case CellKind::GBuf:       return "$_BUF_";
        case CellKind::GAnd:       return "$_AND_";
        case CellKind::GOr:        return "$_OR_";
        case CellKind::GXor:       return "$_XOR_";
        case CellKind::GNand:      return "$_NAND_";
        case CellKind::GNor:       return "$_NOR_";
        case CellKind::GXnor:      return "$_XNOR_";
        case CellKind::GMux:       return "$_MUX_";
        case CellKind::GFa:        return "$_FA_";
        case CellKind::GHa:        return "$_HA_";
        case CellKind::GDff:       return "$_DFF_P_";
        case CellKind::GSdff:      return "$_SDFF_PP0_";
        case CellKind::GAdff:      return "$_DFF_PP0_";
        case CellKind::Instance:   return "$instance";
        case CellKind::TargetCell: return "$target";
    }
    return "$unknown";
}

bool is_generic_gate(CellKind kind) {
    switch (kind) {
        case CellKind::GNot:
        case CellKind::GBuf:
        case CellKind::GAnd:
        case CellKind::GOr:
        case CellKind::GXor:
        case CellKind::GNand:
        case CellKind::GNor:
        case CellKind::GXnor:
        case CellKind::GMux:
        case CellKind::GFa:
        case CellKind::GHa:
        case CellKind::GDff:
        case CellKind::GSdff:
        case CellKind::GAdff:
            return true;
        default:
            return false;
    }
}

bool is_sequential_cell(CellKind kind) {
    switch (kind) {
        case CellKind::Dff:
        case CellKind::Sdff:
        case CellKind::Adff:
        case CellKind::Dlatch:
        case CellKind::GDff:
        case CellKind::GSdff:
        case CellKind::GAdff:
            return true;
        default:
            return false;
    }
}

const char* sync_kind_name(SyncKind kind) {
    switch (kind) {
        case SyncKind::Always:  return "always";
        case SyncKind::Posedge: return "posedge";
        case SyncKind::Negedge: return "negedge";
        case SyncKind::High:    return "high";
        case SyncKind::Low:     return "low";
    }
    return "always";
}

namespace {

std::vector<ProcStmt> clone_stmts(const std::vector<ProcStmt>& src) {
    std::vector<ProcStmt> out;
    out.reserve(src.size());
    for (const auto& stmt : src) {
        if (const auto* assign = std::get_if<ProcAssign>(&stmt)) {
            out.push_back(*assign);
        } else if (const auto* sw = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            out.push_back(*sw ? std::make_unique<ProcSwitch>(**sw) : nullptr);
        }
    }
    return out;
}

} // namespace

ProcCase::ProcCase(const ProcCase& other)
    : compare(other.compare), body(clone_stmts(other.body)) {}

ProcCase& ProcCase::operator=(const ProcCase& other) {
    if (this != &other) {
        compare = other.compare;
        body    = clone_stmts(other.body);
    }
    return *this;
}

Process::Process(const Process& other)
    : name(other.name),
      root_body(clone_stmts(other.root_body)),
      syncs(other.syncs),
      loc(other.loc) {}

Process& Process::operator=(const Process& other) {
    if (this != &other) {
        name      = other.name;
        root_body = clone_stmts(other.root_body);
        syncs     = other.syncs;
        loc       = other.loc;
    }
    return *this;
}

} // namespace neo::ir
