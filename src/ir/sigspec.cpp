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

#include "neo/ir/sigspec.hpp"

#include <algorithm>
#include <stdexcept>

namespace neo::ir {

SigSpec::SigSpec(SigChunk chunk) {
    append(chunk);
}

SigSpec::SigSpec(ConstBits bits) {
    if (!bits.empty()) {
        append(SigChunk::from_const(std::move(bits)));
    }
}

SigSpec::SigSpec(SigBit bit) {
    if (bit.is_wire()) {
        append(SigChunk::from_wire(*bit.wire, bit.offset, 1));
    } else {
        append(SigChunk::from_const(ConstBits({bit.constant})));
    }
}

SigSpec SigSpec::wire(WireId id, uint32_t width, uint32_t offset) {
    if (width == 0) return {};
    return SigSpec(SigChunk::from_wire(id, offset, width));
}

SigSpec SigSpec::constant(uint64_t val, uint32_t width) {
    if (width == 0) return {};
    return SigSpec(ConstBits::from_uint(val, width));
}

SigSpec SigSpec::constant(ConstBits bits) {
    return SigSpec(std::move(bits));
}

SigSpec SigSpec::concat_msb_first(const std::vector<SigSpec>& parts) {
    SigSpec out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        out.append(*it);
    }
    return out;
}

void SigSpec::append(const SigSpec& high_bits) {
    for (const auto& chunk : high_bits.chunks_) {
        append(chunk);
    }
}

void SigSpec::append(const SigChunk& chunk) {
    if (chunk.width == 0) return;
    if (!chunks_.empty()) {
        auto& prev = chunks_.back();
        if (prev.is_wire() && chunk.is_wire() &&
            prev.wire == chunk.wire &&
            prev.offset + prev.width == chunk.offset) {
            prev.width += chunk.width;
            width_ += chunk.width;
            return;
        }
        if (prev.is_const() && chunk.is_const()) {
            prev.constant.bits.insert(prev.constant.bits.end(),
                                      chunk.constant.bits.begin(),
                                      chunk.constant.bits.end());
            prev.width += chunk.width;
            width_ += chunk.width;
            return;
        }
    }
    chunks_.push_back(chunk);
    width_ += chunk.width;
}

SigSpec SigSpec::slice(uint32_t offset, uint32_t len) const {
    if (len == 0) return {};
    if (offset + len > width_) {
        throw std::out_of_range("SigSpec::slice out of bounds");
    }

    SigSpec out;
    uint32_t pos = 0;
    const uint32_t end = offset + len;

    for (const auto& c : chunks_) {
        const uint32_t c_start = pos;
        const uint32_t c_end   = pos + c.width;
        pos = c_end;

        if (c_end <= offset || c_start >= end) continue;

        const uint32_t lo  = std::max(offset, c_start) - c_start;
        const uint32_t hi  = std::min(end, c_end) - c_start;
        const uint32_t sub = hi - lo;

        if (c.is_wire()) {
            out.append(SigChunk::from_wire(*c.wire, c.offset + lo, sub));
        } else {
            ConstBits sub_bits;
            sub_bits.bits.assign(c.constant.bits.begin() + lo,
                                 c.constant.bits.begin() + hi);
            out.append(SigChunk::from_const(std::move(sub_bits)));
        }
    }
    return out;
}

SigBit SigSpec::bit(uint32_t bit_index) const {
    if (bit_index >= width_) {
        throw std::out_of_range("SigSpec::bit out of bounds");
    }
    uint32_t pos = 0;
    for (const auto& c : chunks_) {
        if (bit_index < pos + c.width) {
            const uint32_t local = bit_index - pos;
            if (c.is_wire()) {
                return SigBit::from_wire(*c.wire, c.offset + local);
            }
            return SigBit::from_const(c.constant.bits[local]);
        }
        pos += c.width;
    }
    throw std::out_of_range("SigSpec::bit unreachable");
}

std::vector<SigBit> SigSpec::to_bits() const {
    std::vector<SigBit> out;
    out.reserve(width_);
    for (const auto& c : chunks_) {
        if (c.is_wire()) {
            for (uint32_t i = 0; i < c.width; ++i) {
                out.push_back(SigBit::from_wire(*c.wire, c.offset + i));
            }
        } else {
            for (Bit b : c.constant.bits) {
                out.push_back(SigBit::from_const(b));
            }
        }
    }
    return out;
}

SigSpec SigSpec::from_bits(const std::vector<SigBit>& bits) {
    SigSpec out;
    for (const auto& b : bits) {
        if (b.is_wire()) {
            out.append(SigChunk::from_wire(*b.wire, b.offset, 1));
        } else {
            out.append(SigChunk::from_const(ConstBits({b.constant})));
        }
    }
    return out;
}

SigSpec SigSpec::resized(uint32_t new_width, bool is_signed) const {
    if (new_width == width_) return *this;
    if (new_width == 0) return {};
    if (new_width < width_) return slice(0, new_width);

    SigSpec out = *this;
    const uint32_t pad = new_width - width_;
    if (is_signed && width_ > 0) {
        SigBit msb = bit(width_ - 1);
        for (uint32_t i = 0; i < pad; ++i) {
            out.append(SigSpec(msb));
        }
    } else {
        out.append(SigSpec::constant(ConstBits::fill(Bit::Zero, pad)));
    }
    return out;
}

bool SigSpec::is_const() const {
    for (const auto& c : chunks_) {
        if (c.is_wire()) return false;
    }
    return true;
}

ConstBits SigSpec::as_const() const {
    ConstBits out;
    out.bits.reserve(width_);
    for (const auto& c : chunks_) {
        if (c.is_wire()) {
            throw std::logic_error("SigSpec::as_const called on non-constant signal");
        }
        out.bits.insert(out.bits.end(), c.constant.bits.begin(), c.constant.bits.end());
    }
    return out;
}

void SigSpec::pack() {
    auto old = std::move(chunks_);
    chunks_.clear();
    width_ = 0;
    for (const auto& c : old) {
        append(c);
    }
}

} // namespace neo::ir
