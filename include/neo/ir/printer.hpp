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

namespace neo::ir {

void print_sigspec(std::ostream& os, const Module& mod, const SigSpec& sig);
void print_module(std::ostream& os, const Module& mod);
void print_design(std::ostream& os, const Design& design);

std::string dump_ir(const Module& mod);
std::string dump_ir(const Design& design);

} // namespace neo::ir
