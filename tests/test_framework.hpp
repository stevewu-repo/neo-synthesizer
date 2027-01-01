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

#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace neo::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        registry().push_back(TestCase{std::move(name), std::move(fn)});
    }
};

#define NEO_TEST(name)                                                   \
    static void test_fn_##name();                                        \
    static ::neo::test::Registrar reg_##name(#name, test_fn_##name);     \
    static void test_fn_##name()

#define NEO_EXPECT(cond)                                                 \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::ostringstream oss;                                      \
            oss << __FILE__ << ":" << __LINE__ << ": failed: " << #cond; \
            throw std::runtime_error(oss.str());                         \
        }                                                                \
    } while (0)

#define NEO_EXPECT_EQ(a, b)                                              \
    do {                                                                 \
        const auto& _a = (a);                                            \
        const auto& _b = (b);                                            \
        if (!(_a == _b)) {                                               \
            std::ostringstream oss;                                      \
            oss << __FILE__ << ":" << __LINE__ << ": expected " << #a    \
                << " == " << #b;                                         \
            throw std::runtime_error(oss.str());                         \
        }                                                                \
    } while (0)

} // namespace neo::test
