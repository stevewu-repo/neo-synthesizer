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

#include "neo/ir/module.hpp"

#include <optional>
#include <string>
#include <vector>

namespace neo::ir {

class Design {
public:
    std::vector<Module> modules;
    std::optional<ModuleId> top_module;

    Module& add_module(std::string name) {
        Module m;
        m.id   = static_cast<ModuleId>(modules.size());
        m.name = std::move(name);
        modules.push_back(std::move(m));
        return modules.back();
    }

    Module* find_module(const std::string& name) {
        for (auto& m : modules) {
            if (m.name == name) return &m;
        }
        return nullptr;
    }

    const Module* find_module(const std::string& name) const {
        for (const auto& m : modules) {
            if (m.name == name) return &m;
        }
        return nullptr;
    }

    Module* top() {
        if (!top_module || *top_module >= modules.size()) return nullptr;
        return &modules[*top_module];
    }

    const Module* top() const {
        if (!top_module || *top_module >= modules.size()) return nullptr;
        return &modules[*top_module];
    }
};

} // namespace neo::ir
