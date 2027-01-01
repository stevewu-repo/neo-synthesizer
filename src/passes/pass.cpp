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

#include "neo/passes/pass.hpp"
#include "neo/ir/verifier.hpp"

namespace neo::passes {

void PassManager::add_pass(std::unique_ptr<IPass> pass) {
    passes_.push_back(std::move(pass));
}

PassResult PassManager::run(ir::Design& design) {
    PassResult total;
    for (const auto& pass : passes_) {
        PassResult r = pass->run(design);
        total.changed = total.changed || r.changed;
        for (auto& w : r.warnings) {
            total.warnings.push_back("[" + std::string(pass->name()) + "] " + std::move(w));
        }
        if (!r.ok) {
            total.ok = false;
            for (auto& e : r.errors) {
                total.errors.push_back("[" + std::string(pass->name()) + "] " + std::move(e));
            }
            return total;
        }
        if (verify_each_) {
            auto vr = ir::verify(design);
            if (!vr.ok) {
                total.ok = false;
                for (auto& e : vr.errors) {
                    total.errors.push_back("[verify after " + std::string(pass->name()) + "] " +
                                           std::move(e));
                }
                return total;
            }
        }
    }
    return total;
}

} // namespace neo::passes
