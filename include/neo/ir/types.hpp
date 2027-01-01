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

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace neo::ir {

using WireId   = uint32_t;
using CellId   = uint32_t;
using ModuleId = uint32_t;

inline constexpr uint32_t kInvalidId = UINT32_MAX;

/// 4-state logic value used across RTL constants and gate lowering.
enum class Bit : uint8_t {
    Zero = 0,
    One  = 1,
    X    = 2,
    Z    = 3,
};

inline char bit_to_char(Bit b) {
    switch (b) {
        case Bit::Zero: return '0';
        case Bit::One:  return '1';
        case Bit::X:    return 'x';
        case Bit::Z:    return 'z';
    }
    return 'x';
}

inline Bit char_to_bit(char c) {
    switch (c) {
        case '0': return Bit::Zero;
        case '1': return Bit::One;
        case 'z':
        case 'Z': return Bit::Z;
        default:  return Bit::X;
    }
}

/// Arbitrary-width 4-state constant value (LSB at index 0).
struct ConstBits {
    std::vector<Bit> bits;

    ConstBits() = default;
    explicit ConstBits(std::vector<Bit> b) : bits(std::move(b)) {}

    static ConstBits from_uint(uint64_t val, uint32_t width) {
        ConstBits c;
        c.bits.reserve(width);
        for (uint32_t i = 0; i < width; ++i) {
            c.bits.push_back(((val >> i) & 1ULL) ? Bit::One : Bit::Zero);
        }
        return c;
    }

    static ConstBits from_bool(bool v) {
        return ConstBits({v ? Bit::One : Bit::Zero});
    }

    static ConstBits fill(Bit b, uint32_t width) {
        return ConstBits(std::vector<Bit>(width, b));
    }

    static ConstBits from_bin_msb(std::string_view sv) {
        ConstBits c;
        c.bits.reserve(sv.size());
        for (auto it = sv.rbegin(); it != sv.rend(); ++it) {
            if (*it == '_') continue;
            c.bits.push_back(char_to_bit(*it));
        }
        return c;
    }

    uint32_t width() const { return static_cast<uint32_t>(bits.size()); }
    bool empty() const { return bits.empty(); }

    bool is_fully_defined() const {
        for (Bit b : bits) {
            if (b != Bit::Zero && b != Bit::One) return false;
        }
        return true;
    }

    bool is_zero() const {
        for (Bit b : bits) {
            if (b != Bit::Zero) return false;
        }
        return !bits.empty();
    }

    bool is_ones() const {
        for (Bit b : bits) {
            if (b != Bit::One) return false;
        }
        return !bits.empty();
    }

    uint64_t to_uint64() const {
        uint64_t v = 0;
        const uint32_t n = width() < 64 ? width() : 64;
        for (uint32_t i = 0; i < n; ++i) {
            if (bits[i] == Bit::One) v |= (1ULL << i);
        }
        return v;
    }

    /// Format as Verilog binary literal (e.g. 4'b1010).
    std::string to_verilog_string() const {
        std::string s = std::to_string(width()) + "'b";
        if (bits.empty()) return "0'b0";
        for (auto it = bits.rbegin(); it != bits.rend(); ++it) {
            s.push_back(bit_to_char(*it));
        }
        return s;
    }

    bool operator==(const ConstBits& other) const = default;
};

struct SourceLoc {
    std::string file;
    uint32_t line = 0;
    uint32_t col  = 0;

    bool valid() const { return !file.empty() && line > 0; }
};

} // namespace neo::ir
