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

#include <cstdint>
#include <utility>
#include <vector>

namespace neo::dw {

/// Parallel-prefix / carry-propagate adder architecture selection.
enum class AdderArch : uint8_t {
    Auto,       // Ripple for W < 6, BrentKung for 6..23, HanCarlson for W >= 24
    Ripple,     // O(W) depth, minimal area
    BrentKung,  // O(2 log W) depth, minimal prefix area (~2W cells)
    HanCarlson, // O(log W + 1) depth, half the prefix gates of KoggeStone
    KoggeStone, // O(log W) depth, minimum delay (fanout <= 2)
};

/// Multiplier architecture selection.
enum class MulArch : uint8_t {
    Auto,        // Array for tiny operands (<5 bits), Booth4Dadda otherwise
    Array,       // Reference shift-and-add ripple array
    Booth4Dadda, // Radix-4 Modified Booth + Dadda 3:2 CSA tree + Prefix CPA
};

struct MulStats {
    uint32_t booth_rows = 0;
    uint32_t csa_fas    = 0;
    uint32_t csa_has    = 0;
    uint32_t csa_stages = 0;
};

/// Build a W-bit adder/subtractor (`a + b` or `a - b`) returning `{sum, cout}`.
std::pair<std::vector<ir::SigBit>, ir::SigBit>
build_adder(ir::Module& mod,
            const std::vector<ir::SigBit>& a,
            const std::vector<ir::SigBit>& b,
            bool subtract = false,
            AdderArch arch = AdderArch::Auto,
            uint32_t arith_src_id = 0);

/// Compress a W-column bit heap down to 2 W-bit rows using a Dadda 3:2 CSA tree
/// (emitting `CellKind::GFa` and `CellKind::GHa` directly for 1-to-1 FA1/HA1 mapping).
std::pair<std::vector<ir::SigBit>, std::vector<ir::SigBit>>
build_dadda_csa(ir::Module& mod,
                std::vector<std::vector<ir::SigBit>> cols,
                MulStats* stats = nullptr,
                bool use_gate_csa = false,
                bool dissolve_all_stages = false);

/// Build a dedicated parallel-prefix incrementer (`a + 1`) or decrementer (`a - 1`)
/// matching DesignWare DW01_inc / DW01_dec (log2(W) depth, half the area of a full adder).
/// Build a dedicated Kogge-Stone parallel-prefix incrementer (`a + cin`) or decrementer
/// (`a - cin`) matching DesignWare DW01_inc / DW01_dec (half the gates of a full adder,
/// minimum ceil(log2 W) prefix-AND depth).
std::vector<ir::SigBit>
build_inc_dec(ir::Module& mod,
              const std::vector<ir::SigBit>& a,
              bool decrement = false,
              ir::SigBit cin = ir::SigBit::from_const(ir::Bit::One));

/// Build a direct parallel-prefix magnitude comparator (`a < b`, signed or unsigned)
/// matching DesignWare DW_cmp (no wasted subtractor sum gates, ceil(log2 W) depth).
ir::SigBit
build_lt_comparator(ir::Module& mod,
                    const std::vector<ir::SigBit>& a,
                    const std::vector<ir::SigBit>& b,
                    bool is_signed = false);

/// Append Radix-4 Modified Booth (or tiny-array) partial-product bits of `a * b` directly
/// into an existing W-column CSA bit heap (enables DC DP_OP multiply-accumulate & MAC fusion).
void append_mul_partial_products(ir::Module& mod,
                                 std::vector<std::vector<ir::SigBit>>& cols,
                                 const std::vector<ir::SigBit>& a_in,
                                 const std::vector<ir::SigBit>& b_in,
                                 uint32_t out_width,
                                 bool is_signed,
                                 MulArch arch = MulArch::Auto,
                                 MulStats* stats = nullptr,
                                 bool negate = false);

/// Build an arbitrary-width signed or unsigned multiplier (`a * b mod 2^out_width`).
/// Defaults to Radix-4 Modified Booth + Dadda 3:2 CSA tree + `cpa_arch` final CPA
/// (`Auto` selects KoggeStone for `eff_w >= 16` and Ripple otherwise; passing `Ripple` with
/// `arith_src_id` enables 2-pass STA to keep non-critical multiplier CPAs as compact FA chains).
std::vector<ir::SigBit>
build_multiplier(ir::Module& mod,
                 const std::vector<ir::SigBit>& a,
                 const std::vector<ir::SigBit>& b,
                 uint32_t out_width,
                 bool is_signed,
                 MulArch arch = MulArch::Auto,
                 MulStats* stats = nullptr,
                 AdderArch cpa_arch = AdderArch::Auto,
                 uint32_t arith_src_id = 0);

} // namespace neo::dw
