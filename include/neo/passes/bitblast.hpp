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

#include <cstdint>
#include <unordered_set>

namespace neo::passes {

struct BitblastConfig {
    /// Maximum number of multipliers (`Mul` / gated `Mul` / negated `Mul`) fused directly into
    /// a single multi-operand `DP_OP` Dadda CSA bit-heap. Default 5 covers 1-mul MACs, 2-mul
    /// FFT butterflies, 4-tap FIR/dot4, and 5-tap IIR biquads while keeping larger 8-mul
    /// systolic arrays (e.g. NVDLA CMAC) decomposed for fast Formality equivalence checking.
    uint32_t max_fused_muls = 5;

    /// When true (Pass 1 of 2-pass slack-aware `compile_ultra`), standalone `Add`/`Sub` cells
    /// default to compact ripple-carry `FA`/`HA` (`AdderArch::Ripple`) unless their 1-based
    /// cell tag (`c.id + 1`) is listed in `fast_adder_ids` (upgraded to minimum-depth
    /// `KoggeStone` in Pass 2 after STA identifies critical/tight adders).
    bool prefer_compact_adders = false;

    /// When true during the Pass-1 STA probe on large designs (which unconditionally re-run
    /// Pass 2), also probe wide 33..96-bit adders/CSAs/multiplier CPAs with tagged `Ripple`
    /// so Pass 2 promotes violating wide adders to minimum-depth `KoggeStone` (DC `pparch`
    /// speed) while non-critical wide adders revert to area-efficient `HanCarlson`.
    bool probe_wide_adders = false;

    /// 1-based `CellId + 1` tags of `Add`/`Sub`/`Mul`/CSA cells that STA identified as deeply
    /// critical in Pass 1 and must use minimum-depth `KoggeStone` in Pass 2.
    std::unordered_set<uint32_t> fast_adder_ids;

    /// 1-based `CellId + 1` tags of moderately tight `Add`/`Sub`/`Mul`/CSA cells promoted to
    /// area-efficient sparse parallel-prefix (`BrentKung` for W <= 16, `HanCarlson` for W > 16)
    /// in Pass 2 (~45-60% fewer prefix gates than `KoggeStone`).
    std::unordered_set<uint32_t> med_adder_ids;
};

/// Lowers word-level RTL cells ($add, $sub, $and, $mux, $dff, ...) into
/// generic 1-bit gate primitives ($_NOT_, $_AND_, $_OR_, $_XOR_, $_MUX_, $_DFF_P_, ...).
class BitblastPass final : public IPass {
public:
    explicit BitblastPass(BitblastConfig cfg = {}) : cfg_(cfg) {}

    std::string_view name() const override { return "bitblast"; }
    PassResult run(ir::Design& design) override;

private:
    BitblastConfig cfg_;
};

} // namespace neo::passes
