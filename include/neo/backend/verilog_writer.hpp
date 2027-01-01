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

namespace neo::backend {

struct VerilogWriterOptions {
    /// Emit behavioral module definitions for generic $_*_ cells at top of file
    /// so the netlist is immediately simulatable in standard Verilog simulators.
    bool emit_generic_cell_defs = false;
    bool emit_header_comment    = true;
};

void write_verilog(std::ostream& os,
                   const ir::Design& design,
                   const VerilogWriterOptions& opts = {});

std::string to_verilog(const ir::Design& design,
                       const VerilogWriterOptions& opts = {});

} // namespace neo::backend
