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

#include <string>
#include <string_view>
#include <vector>

namespace neo::frontend {

struct FrontendOptions {
    std::vector<std::string> files;
    std::vector<std::string> include_dirs;
    std::vector<std::string> defines;
    std::string top_module; // optional: auto-detected if empty
};

struct FrontendResult {
    bool ok = true;
    ir::Design design;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};

/// Abstract RTL frontend boundary.
/// Both `SlangFrontend` (now) and a future custom `SvFrontend` implement this
/// interface and emit pure `neo::ir::Design` with zero frontend type leakage.
class IFrontend {
public:
    virtual ~IFrontend() = default;
    virtual std::string_view name() const = 0;
    virtual FrontendResult load(const FrontendOptions& opts) = 0;
};

} // namespace neo::frontend
