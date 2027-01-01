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
#include <vector>

namespace neo::formal {

struct UniquifyEvent {
    /// Hierarchical RTL instance path from top using '/' separators (e.g. "u_a/u_sub0").
    std::string instance_path;
    /// Unique design name assigned to this instance in SVF `guide_uniquify`.
    std::string unique_name;
};

struct UngroupEvent {
    std::string parent_module;
    std::string instance_name;
    std::string child_module;
};

struct RegMapEvent {
    /// Hierarchical RTL path using '/' for instances and '.' for generate blocks
    /// (e.g. "u_alu/acc" or "u_soc/core/ifu/genblk10.PCMReg/q").
    std::string rtl_hier_name;
    uint32_t bit_index = 0;
    uint32_t width     = 1;
    /// Mapped DFF instance name in the flat implementation netlist (e.g. "acc_reg_0_" or "rf_reg_1_0_").
    std::string impl_cell_name;
    /// Q net name in the flat implementation netlist.
    std::string impl_net_name;
    /// Multi-dimensional SV array indices (outermost first, e.g. {row, col} for rf_reg[row][col]).
    /// Empty for scalars (`_reg`); when empty and width > 1 falls back to `[bit_index]`.
    std::vector<int32_t> dim_indices;
};

struct ConstRegEvent {
    std::string rtl_hier_name;
    uint32_t bit_index = 0;
    uint32_t width     = 1;
    bool const_val     = false;
    std::vector<int32_t> dim_indices;
};

struct RegMergeEvent {
    std::string from_rtl_hier_name;
    uint32_t from_bit_index = 0;
    uint32_t from_width     = 1;
    std::vector<int32_t> from_dim_indices;

    std::string to_rtl_hier_name;
    uint32_t to_bit_index = 0;
    uint32_t to_width     = 1;
    std::vector<int32_t> to_dim_indices;
};

struct InvRegEvent {
    std::string rtl_hier_name;
    uint32_t bit_index = 0;
    uint32_t width     = 1;
    std::vector<int32_t> dim_indices;
};

/// Records synthesis transformations needed by formal equivalence tools
/// (Synopsys Formality SVF / fm_shell TCL, Cadence Conformal LEC).
struct GuidanceLog {
    std::vector<UniquifyEvent> uniquifies;
    std::vector<UngroupEvent> ungroups;
    std::vector<RegMapEvent> reg_maps;
    std::vector<ConstRegEvent> const_regs;
    std::vector<RegMergeEvent> reg_merges;
    std::vector<InvRegEvent> inv_regs;

    void clear() {
        uniquifies.clear();
        ungroups.clear();
        reg_maps.clear();
        const_regs.clear();
        reg_merges.clear();
        inv_regs.clear();
    }
};

struct FormalityOptions {
    std::vector<std::string> rtl_files;
    std::string top_module;
    std::string impl_verilog_path;
    std::string liberty_path;
    std::string svf_path;
};

/// Emit Synopsys ASCII SVF guidance (guide_ungroup, guide_change_names, guide_reg_constant).
void write_svf(std::ostream& os,
               const GuidanceLog& log,
               const ir::Design& design,
               const FormalityOptions& opts = {});

std::string to_svf(const GuidanceLog& log,
                   const ir::Design& design,
                   const FormalityOptions& opts = {});

/// Emit a ready-to-run Synopsys Formality (`fm_shell`) verification Tcl script
/// including `set_user_match` for flattened registers and optional `set_svf`.
void write_formality_tcl(std::ostream& os,
                         const GuidanceLog& log,
                         const ir::Design& design,
                         const FormalityOptions& opts);

std::string to_formality_tcl(const GuidanceLog& log,
                             const ir::Design& design,
                             const FormalityOptions& opts);

/// Emit a Formality Tcl snippet defining mathematically sound `set_cutpoint` + `set_user_match`
/// pairs for preserved arithmetic boundaries (`Wire::formal_cut`, e.g. multiplier outputs in
/// multi-lane MAC cones). Returns the number of cutpoint pairs written.
size_t write_cutpoints_tcl(std::ostream& os,
                           const ir::Design& design,
                           const FormalityOptions& opts = {});

/// Convert a Neo flattened signal name (`u_sub__reg_x`) to hierarchical RTL path (`u_sub/reg_x`).
std::string flattened_to_hier_path(const std::string& flat_name);

} // namespace neo::formal
