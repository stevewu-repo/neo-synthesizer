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

#include "neo/ir/types.hpp"

#include <optional>
#include <vector>

namespace neo::ir {

/// A single contiguous bit-range of a wire, or a constant bit vector.
struct SigChunk {
    std::optional<WireId> wire; // std::nullopt => constant chunk
    uint32_t offset = 0;        // LSB offset inside wire (when wire is set)
    uint32_t width  = 0;
    ConstBits constant;         // used when !wire

    static SigChunk from_wire(WireId w, uint32_t offset, uint32_t width) {
        SigChunk c;
        c.wire   = w;
        c.offset = offset;
        c.width  = width;
        return c;
    }

    static SigChunk from_const(ConstBits bits) {
        SigChunk c;
        c.width    = bits.width();
        c.constant = std::move(bits);
        return c;
    }

    bool is_wire() const { return wire.has_value(); }
    bool is_const() const { return !wire.has_value(); }

    bool operator==(const SigChunk& other) const = default;
};

/// A single-bit reference extracted from a SigSpec.
struct SigBit {
    std::optional<WireId> wire; // std::nullopt => constant bit
    uint32_t offset = 0;
    Bit constant    = Bit::Zero;

    static SigBit from_wire(WireId w, uint32_t off) {
        return SigBit{w, off, Bit::Zero};
    }
    static SigBit from_const(Bit b) {
        return SigBit{std::nullopt, 0, b};
    }

    bool is_wire() const { return wire.has_value(); }
    bool is_const() const { return !wire.has_value(); }

    bool operator==(const SigBit& other) const = default;
};

/// Ordered concatenation of SigChunks (LSB-first: chunks[0] is lowest bits).
/// Used uniformly for cell ports, continuous assignments, and process targets.
class SigSpec {
public:
    SigSpec() = default;
    explicit SigSpec(SigChunk chunk);
    explicit SigSpec(ConstBits bits);
    explicit SigSpec(SigBit bit);

    static SigSpec wire(WireId id, uint32_t width, uint32_t offset = 0);
    static SigSpec constant(uint64_t val, uint32_t width);
    static SigSpec constant(ConstBits bits);
    static SigSpec concat_msb_first(const std::vector<SigSpec>& parts);

    uint32_t width() const { return width_; }
    bool empty() const { return width_ == 0; }
    const std::vector<SigChunk>& chunks() const { return chunks_; }

    /// Append higher-order bits (chunks are stored LSB-first).
    void append(const SigSpec& high_bits);
    void append(const SigChunk& chunk);

    /// Extract [offset + len - 1 : offset].
    SigSpec slice(uint32_t offset, uint32_t len) const;

    /// Extract a single bit at index `bit_index` (0 = LSB).
    SigBit bit(uint32_t bit_index) const;

    /// Expand into individual SigBits (index 0 = LSB).
    std::vector<SigBit> to_bits() const;

    /// Build a compacted SigSpec from individual SigBits (index 0 = LSB).
    static SigSpec from_bits(const std::vector<SigBit>& bits);

    /// Zero-extend or sign-extend (or truncate) to `new_width`.
    SigSpec resized(uint32_t new_width, bool is_signed = false) const;

    bool is_const() const;
    ConstBits as_const() const;

    /// Merge adjacent contiguous wire/constant chunks.
    void pack();

    bool operator==(const SigSpec& other) const = default;

private:
    std::vector<SigChunk> chunks_;
    uint32_t width_ = 0;
};

} // namespace neo::ir
