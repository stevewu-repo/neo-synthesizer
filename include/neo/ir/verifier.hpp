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
#include <vector>

namespace neo::ir {

struct VerificationResult {
    bool ok = true;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;

    void add_error(std::string msg) {
        ok = false;
        errors.push_back(std::move(msg));
    }

    void add_warning(std::string msg) {
        warnings.push_back(std::move(msg));
    }
};

VerificationResult verify(const Module& mod);
VerificationResult verify(const Design& design);

} // namespace neo::ir
