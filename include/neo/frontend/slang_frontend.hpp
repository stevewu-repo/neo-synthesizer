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

#include "neo/frontend/frontend.hpp"

namespace neo::frontend {

/// SystemVerilog frontend backed by `MikePopoloski/slang`.
/// All slang AST types stay strictly inside `src/frontend/slang_frontend.cpp`.
class SlangFrontend final : public IFrontend {
public:
    std::string_view name() const override { return "slang"; }
    FrontendResult load(const FrontendOptions& opts) override;

    static bool is_available();
};

} // namespace neo::frontend
