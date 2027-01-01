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

namespace neo::passes {

/// Lowers behavioral `Process` blocks into structural `$mux` trees and `$dff`/`$adff` cells.
class ProcLowerPass final : public IPass {
public:
    std::string_view name() const override { return "proc_lower"; }
    PassResult run(ir::Design& design) override;
};

} // namespace neo::passes
