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

#include "neo/passes/opt_clean.hpp"

#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

namespace {

using namespace neo::ir;

struct SigBitKey {
    WireId wire;
    uint32_t offset;
    bool operator==(const SigBitKey&) const = default;
};

struct SigBitKeyHash {
    size_t operator()(const SigBitKey& k) const {
        return (static_cast<size_t>(k.wire) << 16) ^ static_cast<size_t>(k.offset);
    }
};

bool is_output_port_name(const Cell& c, const std::string& p) {
    if (c.kind == CellKind::GFa || c.kind == CellKind::GHa) {
        return p == "S" || p == "CO";
    }
    if (c.kind == CellKind::Instance || c.kind == CellKind::TargetCell) {
        return p == "Y" || p == "Q" || p == "QA" || p == "QB" || p == "Z" ||
               p == "ZN" || p == "QN" || p == "OUT" || p == "DOUT" || p == "RDATA" ||
               p == "S" || p == "CO";
    }
    return p == "Y" || p == "Q";
}

/// Helper: check if a 1-bit SigSpec is constant 0 or 1.
std::optional<bool> as_const_bool(const SigSpec& s) {
    if (s.width() != 1 || !s.is_const()) return std::nullopt;
    Bit b = s.as_const().bits[0];
    if (b == Bit::Zero) return false;
    if (b == Bit::One) return true;
    return std::nullopt;
}

/// Try to simplify a single cell into one or more direct connections `lhs = rhs`
/// (or mutate the cell in place, e.g., GFa(a,b,0) -> GHa(a,b), returning false to keep it).
std::optional<std::vector<std::pair<SigSpec, SigSpec>>> try_fold_cell(Cell& c, bool& mutated) {
    auto single = [](SigSpec lhs, SigSpec rhs) {
        return std::vector<std::pair<SigSpec, SigSpec>>{{std::move(lhs), std::move(rhs)}};
    };

    switch (c.kind) {
        case CellKind::GBuf:
            return single(c.port("Y"), c.port("A"));

        case CellKind::Not:
        case CellKind::GNot: {
            const SigSpec& a = c.port("A");
            if (a.is_const()) {
                ConstBits cb = a.as_const();
                for (auto& b : cb.bits) {
                    b = (b == Bit::Zero) ? Bit::One : (b == Bit::One ? Bit::Zero : Bit::X);
                }
                return single(c.port("Y"), SigSpec(std::move(cb)));
            }
            break;
        }

        case CellKind::LogicNot: {
            const SigSpec& a = c.port("A");
            if (a.is_const()) {
                bool any_one = false;
                bool any_xz  = false;
                for (Bit b : a.as_const().bits) {
                    if (b == Bit::One) any_one = true;
                    else if (b != Bit::Zero) any_xz = true;
                }
                if (any_one) return single(c.port("Y"), SigSpec::constant(0, 1));
                if (!any_xz) return single(c.port("Y"), SigSpec::constant(1, 1));
            }
            break;
        }

        case CellKind::ReduceAnd: {
            const SigSpec& a = c.port("A");
            auto bits = a.to_bits();
            bool all_one = true;
            for (const auto& sb : bits) {
                if (sb.is_const() && sb.constant == Bit::Zero) {
                    return single(c.port("Y"), SigSpec::constant(0, 1));
                }
                if (!sb.is_const() || sb.constant != Bit::One) all_one = false;
            }
            if (all_one) return single(c.port("Y"), SigSpec::constant(1, 1));
            break;
        }

        case CellKind::ReduceOr: {
            const SigSpec& a = c.port("A");
            auto bits = a.to_bits();
            bool all_zero = true;
            for (const auto& sb : bits) {
                if (sb.is_const() && sb.constant == Bit::One) {
                    return single(c.port("Y"), SigSpec::constant(1, 1));
                }
                if (!sb.is_const() || sb.constant != Bit::Zero) all_zero = false;
            }
            if (all_zero) return single(c.port("Y"), SigSpec::constant(0, 1));
            break;
        }

        case CellKind::ReduceXor: {
            const SigSpec& a = c.port("A");
            if (a.is_const()) {
                uint32_t parity = 0;
                bool ok = true;
                for (Bit b : a.as_const().bits) {
                    if (b == Bit::One) parity ^= 1u;
                    else if (b != Bit::Zero) { ok = false; break; }
                }
                if (ok) return single(c.port("Y"), SigSpec::constant(parity, 1));
            }
            break;
        }

        case CellKind::And: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            const uint32_t w = c.port("Y").width();
            if (a == b && a.width() == w) return single(c.port("Y"), a);
            if (a.is_const() && b.is_const() && a.width() == w && b.width() == w) {
                auto ab = a.as_const().bits;
                auto bb = b.as_const().bits;
                ConstBits out(std::vector<Bit>(w, Bit::Zero));
                for (uint32_t i = 0; i < w; ++i) {
                    if (ab[i] == Bit::Zero || bb[i] == Bit::Zero) out.bits[i] = Bit::Zero;
                    else if (ab[i] == Bit::One && bb[i] == Bit::One) out.bits[i] = Bit::One;
                    else out.bits[i] = Bit::X;
                }
                return single(c.port("Y"), SigSpec(std::move(out)));
            }
            if (a.is_const() && a.width() == w) {
                bool all0 = true, all1 = true;
                for (Bit bit : a.as_const().bits) {
                    if (bit != Bit::Zero) all0 = false;
                    if (bit != Bit::One) all1 = false;
                }
                if (all0) return single(c.port("Y"), SigSpec::constant(0, w));
                if (all1 && b.width() == w) return single(c.port("Y"), b);
            }
            if (b.is_const() && b.width() == w) {
                bool all0 = true, all1 = true;
                for (Bit bit : b.as_const().bits) {
                    if (bit != Bit::Zero) all0 = false;
                    if (bit != Bit::One) all1 = false;
                }
                if (all0) return single(c.port("Y"), SigSpec::constant(0, w));
                if (all1 && a.width() == w) return single(c.port("Y"), a);
            }
            break;
        }

        case CellKind::Or: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            const uint32_t w = c.port("Y").width();
            if (a == b && a.width() == w) return single(c.port("Y"), a);
            if (a.is_const() && b.is_const() && a.width() == w && b.width() == w) {
                auto ab = a.as_const().bits;
                auto bb = b.as_const().bits;
                ConstBits out(std::vector<Bit>(w, Bit::Zero));
                for (uint32_t i = 0; i < w; ++i) {
                    if (ab[i] == Bit::One || bb[i] == Bit::One) out.bits[i] = Bit::One;
                    else if (ab[i] == Bit::Zero && bb[i] == Bit::Zero) out.bits[i] = Bit::Zero;
                    else out.bits[i] = Bit::X;
                }
                return single(c.port("Y"), SigSpec(std::move(out)));
            }
            if (a.is_const() && a.width() == w) {
                bool all0 = true, all1 = true;
                for (Bit bit : a.as_const().bits) {
                    if (bit != Bit::Zero) all0 = false;
                    if (bit != Bit::One) all1 = false;
                }
                if (all1) return single(c.port("Y"), SigSpec(ConstBits(std::vector<Bit>(w, Bit::One))));
                if (all0 && b.width() == w) return single(c.port("Y"), b);
            }
            if (b.is_const() && b.width() == w) {
                bool all0 = true, all1 = true;
                for (Bit bit : b.as_const().bits) {
                    if (bit != Bit::Zero) all0 = false;
                    if (bit != Bit::One) all1 = false;
                }
                if (all1) return single(c.port("Y"), SigSpec(ConstBits(std::vector<Bit>(w, Bit::One))));
                if (all0 && a.width() == w) return single(c.port("Y"), a);
            }
            break;
        }

        case CellKind::Xor: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            const uint32_t w = c.port("Y").width();
            if (a == b && a.width() == w) return single(c.port("Y"), SigSpec::constant(0, w));
            if (a.is_const() && b.is_const() && a.width() == w && b.width() == w) {
                auto ab = a.as_const().bits;
                auto bb = b.as_const().bits;
                ConstBits out(std::vector<Bit>(w, Bit::Zero));
                for (uint32_t i = 0; i < w; ++i) {
                    if ((ab[i] == Bit::Zero || ab[i] == Bit::One) &&
                        (bb[i] == Bit::Zero || bb[i] == Bit::One)) {
                        out.bits[i] = (ab[i] != bb[i]) ? Bit::One : Bit::Zero;
                    } else {
                        out.bits[i] = Bit::X;
                    }
                }
                return single(c.port("Y"), SigSpec(std::move(out)));
            }
            if (a.is_const() && a.width() == w) {
                bool all0 = true;
                for (Bit bit : a.as_const().bits) if (bit != Bit::Zero) all0 = false;
                if (all0 && b.width() == w) return single(c.port("Y"), b);
            }
            if (b.is_const() && b.width() == w) {
                bool all0 = true;
                for (Bit bit : b.as_const().bits) if (bit != Bit::Zero) all0 = false;
                if (all0 && a.width() == w) return single(c.port("Y"), a);
            }
            break;
        }

        case CellKind::Add:
        case CellKind::Sub: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            const uint32_t w = c.port("Y").width();
            auto is_const_zero = [](const SigSpec& s) {
                return s.is_const() && s.as_const().is_fully_defined() &&
                       s.width() <= 64 && s.as_const().to_uint64() == 0;
            };
            if (a.is_const() && b.is_const() && w <= 64 &&
                a.as_const().is_fully_defined() && b.as_const().is_fully_defined()) {
                uint64_t av = a.as_const().to_uint64();
                uint64_t bv = b.as_const().to_uint64();
                uint64_t r = (c.kind == CellKind::Add) ? (av + bv) : (av - bv);
                return single(c.port("Y"), SigSpec::constant(r, w));
            }
            if (c.kind == CellKind::Add) {
                if (is_const_zero(a) && b.width() == w) return single(c.port("Y"), b);
                if (is_const_zero(b) && a.width() == w) return single(c.port("Y"), a);
            } else {
                if (is_const_zero(b) && a.width() == w) return single(c.port("Y"), a);
                if (a == b) return single(c.port("Y"), SigSpec::constant(0, w));
            }
            break;
        }

        case CellKind::Eq:
        case CellKind::Ne: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            const bool is_eq = (c.kind == CellKind::Eq);
            if (a == b) return single(c.port("Y"), SigSpec::constant(is_eq ? 1 : 0, 1));
            if (a.is_const() && b.is_const() && a.width() <= 64 && b.width() <= 64 &&
                a.as_const().is_fully_defined() && b.as_const().is_fully_defined()) {
                bool eq = (a.as_const().to_uint64() == b.as_const().to_uint64());
                return single(c.port("Y"), SigSpec::constant((eq == is_eq) ? 1 : 0, 1));
            }
            break;
        }

        case CellKind::GAnd: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            if (auto ca = as_const_bool(a)) {
                return single(c.port("Y"), *ca ? b : SigSpec::constant(0, 1));
            }
            if (auto cb = as_const_bool(b)) {
                return single(c.port("Y"), *cb ? a : SigSpec::constant(0, 1));
            }
            if (a == b) return single(c.port("Y"), a);
            break;
        }

        case CellKind::GNand: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            if (auto ca = as_const_bool(a)) {
                if (!*ca) return single(c.port("Y"), SigSpec::constant(1, 1));
                c.kind = CellKind::GNot;
                c.ports = {{"A", b}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            if (auto cb = as_const_bool(b)) {
                if (!*cb) return single(c.port("Y"), SigSpec::constant(1, 1));
                c.kind = CellKind::GNot;
                c.ports = {{"A", a}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            break;
        }

        case CellKind::GOr: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            if (auto ca = as_const_bool(a)) {
                return single(c.port("Y"), *ca ? SigSpec::constant(1, 1) : b);
            }
            if (auto cb = as_const_bool(b)) {
                return single(c.port("Y"), *cb ? SigSpec::constant(1, 1) : a);
            }
            if (a == b) return single(c.port("Y"), a);
            break;
        }

        case CellKind::GNor: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            if (auto ca = as_const_bool(a)) {
                if (*ca) return single(c.port("Y"), SigSpec::constant(0, 1));
                c.kind = CellKind::GNot;
                c.ports = {{"A", b}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            if (auto cb = as_const_bool(b)) {
                if (*cb) return single(c.port("Y"), SigSpec::constant(0, 1));
                c.kind = CellKind::GNot;
                c.ports = {{"A", a}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            break;
        }

        case CellKind::GXor: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            auto ca = as_const_bool(a);
            auto cb = as_const_bool(b);
            if (ca && cb) return single(c.port("Y"), SigSpec::constant(*ca != *cb ? 1 : 0, 1));
            if (ca && !*ca) return single(c.port("Y"), b);
            if (cb && !*cb) return single(c.port("Y"), a);
            if (ca && *ca) {
                c.kind = CellKind::GNot;
                c.ports = {{"A", b}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            if (cb && *cb) {
                c.kind = CellKind::GNot;
                c.ports = {{"A", a}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            if (a == b) return single(c.port("Y"), SigSpec::constant(0, 1));
            break;
        }

        case CellKind::GXnor: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            auto ca = as_const_bool(a);
            auto cb = as_const_bool(b);
            if (ca && cb) return single(c.port("Y"), SigSpec::constant(*ca == *cb ? 1 : 0, 1));
            if (ca && *ca) return single(c.port("Y"), b);
            if (cb && *cb) return single(c.port("Y"), a);
            if (ca && !*ca) {
                c.kind = CellKind::GNot;
                c.ports = {{"A", b}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            if (cb && !*cb) {
                c.kind = CellKind::GNot;
                c.ports = {{"A", a}, {"Y", c.port("Y")}};
                mutated = true;
                return std::nullopt;
            }
            if (a == b) return single(c.port("Y"), SigSpec::constant(1, 1));
            break;
        }

        case CellKind::Mux:
        case CellKind::GMux: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            const SigSpec& s = c.port("S");
            if (a == b) return single(c.port("Y"), a);
            if (auto cs = as_const_bool(s)) {
                return single(c.port("Y"), *cs ? b : a);
            }
            // Don't-care (X) branch elimination (standard IEEE 1800 synthesis semantics):
            // mux('bx, b, s) -> b and mux(a, 'bx, s) -> a. Collapses Verilog `else q <= 'bx`
            // simulation guards into clean enable muxes so downstream ICG extraction succeeds.
            auto is_all_x = [](const SigSpec& sig) {
                if (!sig.is_const()) return false;
                const auto& bits = sig.as_const().bits;
                if (bits.empty()) return false;
                for (Bit bit : bits) {
                    if (bit != Bit::X) return false;
                }
                return true;
            };
            const uint32_t yw = c.port("Y").width();
            if (is_all_x(a) && b.width() == yw) return single(c.port("Y"), b);
            if (is_all_x(b) && a.width() == yw) return single(c.port("Y"), a);
            if (c.kind == CellKind::GMux) {
                auto ca = as_const_bool(a);
                auto cb = as_const_bool(b);
                if (ca && cb) {
                    if (!*ca && *cb) return single(c.port("Y"), s);
                    if (*ca && !*cb) {
                        c.kind = CellKind::GNot;
                        c.ports = {{"A", s}, {"Y", c.port("Y")}};
                        mutated = true;
                        return std::nullopt;
                    }
                } else if (ca && !*ca) {
                    // mux(0, b, s) = s & b
                    c.kind = CellKind::GAnd;
                    c.ports = {{"A", s}, {"B", b}, {"Y", c.port("Y")}};
                    mutated = true;
                    return std::nullopt;
                } else if (cb && *cb) {
                    // mux(a, 1, s) = a | s
                    c.kind = CellKind::GOr;
                    c.ports = {{"A", a}, {"B", s}, {"Y", c.port("Y")}};
                    mutated = true;
                    return std::nullopt;
                }
            }
            break;
        }

        case CellKind::DynMux: {
            const SigSpec& a = c.port("A");
            const SigSpec& s = c.port("S");
            const SigSpec& y = c.port("Y");
            const uint32_t ew = y.width();
            const uint32_t num_elems = (ew > 0) ? (a.width() / ew) : 0u;
            if (num_elems == 0) break;
            if (s.is_const() && s.as_const().is_fully_defined() && s.width() <= 32u) {
                const uint64_t idx = s.as_const().to_uint64();
                if (idx < num_elems) {
                    return single(y, a.slice(static_cast<uint32_t>(idx) * ew, ew));
                }
                return single(y, SigSpec::constant(0, ew));
            }
            // Uniform table collapse: if every element equals `e0` and either out-of-range
            // indices cannot occur (`num_elems == 2^sw`) or `e0 == 0`, return `e0`.
            const SigSpec e0 = a.slice(0, ew);
            bool all_same = true;
            for (uint32_t i = 1; i < num_elems; ++i) {
                if (a.slice(i * ew, ew) != e0) { all_same = false; break; }
            }
            if (all_same) {
                const bool full_pow2 =
                    (s.width() < 32u) && (num_elems == (1u << s.width()));
                bool e0_zero = e0.is_const();
                if (e0_zero) {
                    for (Bit b : e0.as_const().bits) {
                        if (b != Bit::Zero) { e0_zero = false; break; }
                    }
                }
                if (full_pow2 || e0_zero) {
                    return single(y, e0);
                }
            }
            break;
        }

        case CellKind::GHa: {
            const SigSpec& a = c.port("A");
            const SigSpec& b = c.port("B");
            auto ca = as_const_bool(a);
            auto cb = as_const_bool(b);
            if (ca && cb) {
                int sum = (*ca ? 1 : 0) + (*cb ? 1 : 0);
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"),  SigSpec::constant(sum & 1, 1)},
                    {c.port("CO"), SigSpec::constant((sum >> 1) & 1, 1)},
                };
            }
            if (ca && !*ca) {
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"), b}, {c.port("CO"), SigSpec::constant(0, 1)},
                };
            }
            if (cb && !*cb) {
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"), a}, {c.port("CO"), SigSpec::constant(0, 1)},
                };
            }
            if (a == b) {
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"), SigSpec::constant(0, 1)}, {c.port("CO"), a},
                };
            }
            break;
        }

        case CellKind::GFa: {
            const SigSpec& a  = c.port("A");
            const SigSpec& b  = c.port("B");
            const SigSpec& ci = c.port("CI");
            auto ca = as_const_bool(a);
            auto cb = as_const_bool(b);
            auto cc = as_const_bool(ci);
            if (ca && cb && cc) {
                int sum = (*ca ? 1 : 0) + (*cb ? 1 : 0) + (*cc ? 1 : 0);
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"),  SigSpec::constant(sum & 1, 1)},
                    {c.port("CO"), SigSpec::constant((sum >> 1) & 1, 1)},
                };
            }
            // Any single constant-0 input turns FA into HA!
            if (cc && !*cc) {
                c.kind = CellKind::GHa;
                c.ports = {{"A", a}, {"B", b}, {"S", c.port("S")}, {"CO", c.port("CO")}};
                mutated = true;
                return std::nullopt;
            }
            if (cb && !*cb) {
                c.kind = CellKind::GHa;
                c.ports = {{"A", a}, {"B", ci}, {"S", c.port("S")}, {"CO", c.port("CO")}};
                mutated = true;
                return std::nullopt;
            }
            if (ca && !*ca) {
                c.kind = CellKind::GHa;
                c.ports = {{"A", b}, {"B", ci}, {"S", c.port("S")}, {"CO", c.port("CO")}};
                mutated = true;
                return std::nullopt;
            }
            // Identical pair: FA(x, x, y) -> S = y, CO = x!
            if (a == b) {
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"), ci}, {c.port("CO"), a},
                };
            }
            if (a == ci) {
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"), b}, {c.port("CO"), a},
                };
            }
            if (b == ci) {
                return std::vector<std::pair<SigSpec, SigSpec>>{
                    {c.port("S"), a}, {c.port("CO"), b},
                };
            }
            break;
        }

        default:
            break;
    }
    return std::nullopt;
}

/// Try to fold a constant flip-flop (GDff / GAdff whose D input and async reset are provably
/// constant 0/1, OR a monotone-to-0/1 self-hold sync-reset flop like `D = (Q & ~en) & ~rst`
/// matching Synopsys DC OPT-1206) into a constant connection `Q = 1'b0/1'b1`.
std::optional<Bit> try_fold_const_dff(
    const Cell& c,
    const std::unordered_map<SigBitKey, const Cell*, SigBitKeyHash>& bit_drivers) {
    auto is_monotone_const = [&](SigBit root, SigBit q_bit, Bit target, bool& saw_force) -> bool {
        auto rec = [&](SigBit cur, int depth, auto& self) -> bool {
            if (depth > 8) return false;
            if (cur.is_const()) {
                if (cur.constant == target) { saw_force = true; return true; }
                return false;
            }
            if (cur == q_bit) return true;
            if (!cur.is_wire()) return false;
            auto it = bit_drivers.find(SigBitKey{*cur.wire, cur.offset});
            if (it == bit_drivers.end() || !it->second) return false;
            const Cell& dc = *it->second;
            if (target == Bit::Zero && dc.kind == CellKind::GAnd) {
                // (A & B) == 0 whenever either A or B is monotone-0 of Q (and the other forces 0)!
                SigBit a = dc.port("A").bit(0);
                SigBit b = dc.port("B").bit(0);
                bool fa = false, fb = false;
                if (self(a, depth + 1, self)) { saw_force = true; return true; }
                (void)fa; (void)fb;
                if (self(b, depth + 1, self)) { saw_force = true; return true; }
                return false;
            }
            if (target == Bit::One && dc.kind == CellKind::GOr) {
                SigBit a = dc.port("A").bit(0);
                SigBit b = dc.port("B").bit(0);
                if (self(a, depth + 1, self)) { saw_force = true; return true; }
                if (self(b, depth + 1, self)) { saw_force = true; return true; }
                return false;
            }
            if (dc.kind == CellKind::GMux) {
                SigBit a = dc.port("A").bit(0);
                SigBit b = dc.port("B").bit(0);
                // mux(a, b, s) is monotone-target iff BOTH a and b are monotone-target!
                bool prev_force = saw_force;
                if (self(a, depth + 1, self) && self(b, depth + 1, self)) {
                    return true;
                }
                saw_force = prev_force;
                return false;
            }
            return false;
        };
        saw_force = false;
        return rec(root, 0, rec) && saw_force;
    };

    if (c.kind == CellKind::GDff) {
        const SigSpec& d   = c.port("D");
        const SigSpec& q   = c.port("Q");
        const SigSpec& clk = c.port("CLK");
        if (d.width() != 1 || q.width() != 1 || clk.is_const()) return std::nullopt;
        if (auto dv = as_const_bool(d)) return *dv ? Bit::One : Bit::Zero;
        if (q.bit(0).is_wire()) {
            bool forced = false;
            if (is_monotone_const(d.bit(0), q.bit(0), Bit::Zero, forced)) return Bit::Zero;
            if (is_monotone_const(d.bit(0), q.bit(0), Bit::One, forced)) return Bit::One;
        }
        return std::nullopt;
    }
    if (c.kind == CellKind::GAdff) {
        const SigSpec& d    = c.port("D");
        const SigSpec& q    = c.port("Q");
        const SigSpec& arst = c.port("ARST");
        const SigSpec& clk  = c.port("CLK");
        if (d.width() != 1 || q.width() != 1) return std::nullopt;
        const bool arst_pol = c.param_bool("ARST_POLARITY", true);
        const Bit arst_val =
            (c.has_param("ARST_VALUE") && !c.params.at("ARST_VALUE").bits.empty())
                ? c.params.at("ARST_VALUE").bits[0]
                : Bit::Zero;
        if (arst_val != Bit::Zero && arst_val != Bit::One) return std::nullopt;

        if (auto rv = as_const_bool(arst)) {
            const bool arst_active = (*rv == arst_pol);
            if (arst_active) return arst_val;
            // Async reset permanently inactive -> behaves as plain GDff.
            if (!clk.is_const()) {
                if (auto dv = as_const_bool(d)) return *dv ? Bit::One : Bit::Zero;
                if (q.bit(0).is_wire()) {
                    bool forced = false;
                    if (is_monotone_const(d.bit(0), q.bit(0), Bit::Zero, forced)) return Bit::Zero;
                    if (is_monotone_const(d.bit(0), q.bit(0), Bit::One, forced)) return Bit::One;
                }
            }
            return std::nullopt;
        }
        // Dynamic async reset: fold if D is always constant (or monotone-const) matching ARST_VALUE!
        if (!clk.is_const()) {
            if (auto dv = as_const_bool(d)) {
                const Bit dbit = *dv ? Bit::One : Bit::Zero;
                if (dbit == arst_val) return dbit;
            }
            if (q.bit(0).is_wire()) {
                bool forced = false;
                if (is_monotone_const(d.bit(0), q.bit(0), arst_val, forced)) return arst_val;
            }
        }
        return std::nullopt;
    }
    return std::nullopt;
}

bool clean_module(Module& mod,
                  const OptCleanConfig& cfg,
                  formal::GuidanceLog* guidance,
                  OptCleanStats& stats) {
    bool changed = false;
    bool ran_pri_mux_balance = false;
    bool ran_xor_balance     = false;

    // 0. Tie genuinely undriven internal (non-port) wire bits to 0 (standard ASIC synthesis
    //    semantics, e.g. non-synthesizable `initial $readmemh` ROM arrays or unused bus slots).
    //    Only run after proc_lower (`mod.processes.empty()`) and before Liberty techmap
    //    (so all cell output port names are known exactly, and all Instance/blackbox ports
    //    are conservatively treated as driven to protect SRAM macro outputs).
    bool has_target_cells = false;
    for (const auto& c : mod.cells) {
        if (c.kind == CellKind::TargetCell) {
            has_target_cells = true;
            break;
        }
    }
    if (mod.processes.empty() && !has_target_cells) {
        std::vector<std::vector<uint8_t>> driven(mod.wires.size());
        for (const auto& w : mod.wires) {
            driven[w.id].assign(w.width, (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) ? 1 : 0);
        }
        auto mark_sig_driven = [&](const SigSpec& sig) {
            for (const auto& ch : sig.chunks()) {
                if (!ch.is_wire()) continue;
                auto& d = driven[*ch.wire];
                for (uint32_t k = 0; k < ch.width && ch.offset + k < d.size(); ++k) {
                    d[ch.offset + k] = 1;
                }
            }
        };
        for (const auto& c : mod.cells) {
            for (const auto& [pname, sig] : c.ports) {
                if (c.kind == CellKind::Instance || is_output_port_name(c, pname)) {
                    mark_sig_driven(sig);
                }
            }
        }
        for (const auto& conn : mod.connections) {
            mark_sig_driven(conn.lhs);
        }

        auto tie_undriven_sig = [&](SigSpec& sig) {
            bool any_und = false;
            for (const auto& ch : sig.chunks()) {
                if (!ch.is_wire()) continue;
                if (mod.wires[*ch.wire].is_port()) continue;
                const auto& d = driven[*ch.wire];
                for (uint32_t k = 0; k < ch.width && ch.offset + k < d.size(); ++k) {
                    if (!d[ch.offset + k]) { any_und = true; break; }
                }
                if (any_und) break;
            }
            if (!any_und) return;
            auto bits = sig.to_bits();
            for (auto& b : bits) {
                if (b.is_wire() && !mod.wires[*b.wire].is_port() &&
                    b.offset < driven[*b.wire].size() && !driven[*b.wire][b.offset]) {
                    b = SigBit::from_const(Bit::Zero);
                }
            }
            sig = SigSpec::from_bits(bits);
            changed = true;
        };
        for (auto& c : mod.cells) {
            if (c.kind == CellKind::Instance) continue;
            for (auto& [pname, sig] : c.ports) {
                if (!is_output_port_name(c, pname)) tie_undriven_sig(sig);
            }
        }
        for (auto& conn : mod.connections) {
            tie_undriven_sig(conn.rhs);
        }
    }

    // Iterate folding + copy propagation + DCE until fixpoint.
    // 32 iterations accommodates deep priority-mux / DynMux-hoist chains (up to 32 stages)
    // while exiting immediately when `!iter_changed` on normal designs.
    constexpr int kMaxOptCleanIters = 32;
    for (int iter = 0; iter < kMaxOptCleanIters; ++iter) {
        bool iter_changed = false;

        // 1. Fold trivial / constant cells (and optional constant DFFs) into direct connections.
        std::vector<std::optional<Bit>> dff_const(mod.cells.size());
        if (cfg.sweep_const_dffs) {
            std::unordered_map<SigBitKey, const Cell*, SigBitKeyHash> bit_drivers;
            bit_drivers.reserve(mod.cells.size());
            for (const auto& cell : mod.cells) {
                if (cell.kind == CellKind::GAnd || cell.kind == CellKind::GOr ||
                    cell.kind == CellKind::GMux) {
                    const SigSpec& y = cell.port("Y");
                    if (y.width() == 1 && y.bit(0).is_wire()) {
                        bit_drivers[SigBitKey{*y.bit(0).wire, y.bit(0).offset}] = &cell;
                    }
                }
            }
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                dff_const[ci] = try_fold_const_dff(mod.cells[ci], bit_drivers);
            }
        }

        std::vector<Cell> kept_cells;
        kept_cells.reserve(mod.cells.size());
        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
            auto& c = mod.cells[ci];
            if (cfg.sweep_const_dffs) {
                if (auto cval = dff_const[ci]) {
                    const SigSpec& qsig = c.port("Q");
                    if (guidance && qsig.width() == 1 && qsig.bit(0).is_wire()) {
                        const SigBit qb = qsig.bit(0);
                        const Wire& qw  = mod.wires[*qb.wire];
                        std::vector<int32_t> dim_indices;
                        if (!qw.dims.empty()) {
                            dim_indices.resize(qw.dims.size());
                            uint32_t rem = qb.offset;
                            for (int d = static_cast<int>(qw.dims.size()) - 1; d >= 0; --d) {
                                const uint32_t sz = std::max<uint32_t>(1u, qw.dims[d].size());
                                const uint32_t pos = rem % sz;
                                rem /= sz;
                                dim_indices[d] = qw.dims[d].index_from_pos(pos);
                            }
                        } else if (qw.width > 1) {
                            dim_indices.push_back(static_cast<int32_t>(qb.offset));
                        }
                        const std::string rtl_path =
                            !qw.rtl_hier_name.empty() ? qw.rtl_hier_name
                                                      : formal::flattened_to_hier_path(qw.name);
                        guidance->const_regs.push_back(formal::ConstRegEvent{
                            rtl_path,
                            qb.offset,
                            qw.width,
                            *cval == Bit::One,
                            std::move(dim_indices),
                        });
                    }
                    mod.connect(qsig, SigSpec(SigBit::from_const(*cval)));
                    ++stats.const_dffs_removed;
                    iter_changed = true;
                    continue;
                }
            }
            bool mutated = false;
            if (auto folded = try_fold_cell(c, mutated)) {
                for (auto& [lhs, rhs] : *folded) {
                    mod.connect(std::move(lhs), std::move(rhs));
                }
                iter_changed = true;
            } else {
                if (mutated) iter_changed = true;
                kept_cells.push_back(std::move(c));
            }
        }
        const bool any_folded = (kept_cells.size() != mod.cells.size());
        mod.cells = std::move(kept_cells);
        if (any_folded) {
            mod.rebuild_indices();
        }

        // 1.5. Preserve RTL-named wires driven by word-level `Mul` or gated `And(Mul, mask)`
        //      ONLY when >= 2 multipliers feed the same `Add`/`Sub` MAC tree (e.g., 8-lane
        //      `mout_0 + ... + mout_7`). Standalone single multipliers verify fast without
        //      cutpoints and can share driver gates (e.g., `x * 1 == x`), which would cause
        //      false fails if cut.
        {
            std::unordered_map<WireId, size_t> wire_to_mul;
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const auto& c = mod.cells[ci];
                if (c.kind != CellKind::Mul || !c.has_port("Y")) continue;
                // Skip trivial multiply-by-constant (e.g. `entries * 1` -> `entries`).
                if (c.port("A").is_const() || c.port("B").is_const()) continue;
                const auto& ych = c.port("Y").chunks();
                if (ych.size() == 1 && ych[0].is_wire()) {
                    wire_to_mul[*ych[0].wire] = ci;
                }
            }
            if (wire_to_mul.size() >= 2) {
                // Propagate multiplier ownership through 1-hop `And(Mul, mask)` and
                // single-chunk `assign rtl_wire = prod_wire`.
                std::unordered_map<WireId, size_t> prod_to_mul = wire_to_mul;
                for (const auto& c : mod.cells) {
                    if (c.kind != CellKind::And || !c.has_port("Y")) continue;
                    const auto& ych = c.port("Y").chunks();
                    if (ych.size() != 1 || !ych[0].is_wire()) continue;
                    auto find_mul_in = [&](const SigSpec& s) -> std::optional<size_t> {
                        for (const auto& ch : s.chunks()) {
                            if (ch.is_wire()) {
                                if (auto it = wire_to_mul.find(*ch.wire); it != wire_to_mul.end()) {
                                    return it->second;
                                }
                            }
                        }
                        return std::nullopt;
                    };
                    if (auto m = find_mul_in(c.port("A"))) {
                        prod_to_mul[*ych[0].wire] = *m;
                    } else if (auto m = find_mul_in(c.port("B"))) {
                        prod_to_mul[*ych[0].wire] = *m;
                    }
                }
                // Follow single-chunk connections (exclude multi-chunk concatenations like `{mon, x}`).
                for (int hop = 0; hop < 2; ++hop) {
                    for (const auto& conn : mod.connections) {
                        if (conn.lhs.chunks().size() != 1 || !conn.lhs.chunks()[0].is_wire()) continue;
                        const WireId lw = *conn.lhs.chunks()[0].wire;
                        if (conn.lhs.chunks()[0].width != mod.wires[lw].width) continue;
                        if (prod_to_mul.contains(lw)) continue;
                        for (const auto& ch : conn.rhs.chunks()) {
                            if (ch.is_wire()) {
                                if (auto it = prod_to_mul.find(*ch.wire); it != prod_to_mul.end()) {
                                    prod_to_mul[lw] = it->second;
                                    break;
                                }
                            }
                        }
                    }
                }

                // Map each `Add`/`Sub` output wire -> cell index, then collect all distinct
                // multiplier leaves feeding each additive tree.
                std::unordered_map<WireId, size_t> add_drv;
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    const auto& c = mod.cells[ci];
                    if ((c.kind == CellKind::Add || c.kind == CellKind::Sub) && c.has_port("Y")) {
                        const auto& ych = c.port("Y").chunks();
                        if (ych.size() == 1 && ych[0].is_wire()) add_drv[*ych[0].wire] = ci;
                    }
                }
                std::unordered_set<WireId> mac_prod_wires;
                std::unordered_set<size_t> visited_adds;
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    const auto& root = mod.cells[ci];
                    if (root.kind != CellKind::Add && root.kind != CellKind::Sub) continue;
                    std::unordered_set<size_t> tree_muls;
                    std::vector<WireId> tree_prods;
                    std::unordered_set<size_t> seen_c;
                    auto walk = [&](size_t idx, auto& self) -> void {
                        if (!seen_c.insert(idx).second) return;
                        const auto& ac = mod.cells[idx];
                        for (const char* pn : {"A", "B"}) {
                            if (!ac.has_port(pn)) continue;
                            for (const auto& ch : ac.port(pn).chunks()) {
                                if (!ch.is_wire()) continue;
                                const WireId w = *ch.wire;
                                if (auto ait = add_drv.find(w); ait != add_drv.end()) {
                                    self(ait->second, self);
                                } else if (auto mit = prod_to_mul.find(w); mit != prod_to_mul.end()) {
                                    tree_muls.insert(mit->second);
                                    tree_prods.push_back(w);
                                }
                            }
                        }
                    };
                    walk(ci, walk);
                    // Only mark multiplier product wires as formal cutpoints when an additive
                    // tree sums > 5 multipliers (exceeding BitblastConfig::max_fused_muls = 5,
                    // e.g. 8-mul systolic CMAC arrays). Trees with 2..5 multipliers (4-tap FIR,
                    // dot4, 5-tap IIR biquad) fuse into a single unified DP_OP Booth+Dadda CSA!
                    constexpr size_t kMinMultiMulCutThreshold = 6u;
                    if (tree_muls.size() >= kMinMultiMulCutThreshold) {
                        for (WireId pw : tree_prods) mac_prod_wires.insert(pw);
                    }
                }

                for (WireId wid : mac_prod_wires) {
                    Wire& w = mod.wires[wid];
                    if (w.is_port()) continue;
                    const std::string& h = w.rtl_hier_name.empty() ? w.name : w.rtl_hier_name;
                    const size_t slash = h.rfind('/');
                    const std::string_view leaf =
                        (slash == std::string::npos) ? std::string_view(h)
                                                     : std::string_view(h).substr(slash + 1);
                    if (!leaf.empty() && leaf[0] != '_') {
                        w.formal_cut = true;
                    }
                }
            }
        }

        // 2. Build bit-level alias map from connections whose LHS is an internal (non-port) wire.
        std::unordered_map<SigBitKey, SigBit, SigBitKeyHash> alias;
        for (const auto& conn : mod.connections) {
            auto lhs_bits = conn.lhs.to_bits();
            auto rhs_bits = conn.rhs.to_bits();
            for (size_t i = 0; i < lhs_bits.size(); ++i) {
                if (!lhs_bits[i].is_wire()) continue;
                const Wire& w = mod.wires[*lhs_bits[i].wire];
                if (w.is_port() || w.formal_cut) continue; // Keep port & formal-cut assignments intact.
                alias[SigBitKey{*lhs_bits[i].wire, lhs_bits[i].offset}] = rhs_bits[i];
            }
        }

        auto resolve_bit = [&](SigBit b) {
            for (int depth = 0; depth < 32 && b.is_wire(); ++depth) {
                auto it = alias.find(SigBitKey{*b.wire, b.offset});
                if (it == alias.end() || it->second == b) break;
                b = it->second;
            }
            return b;
        };

        auto rewrite_sig = [&](SigSpec& sig) {
            auto bits = sig.to_bits();
            bool diff = false;
            for (auto& b : bits) {
                SigBit nb = resolve_bit(b);
                if (nb != b) {
                    b = nb;
                    diff = true;
                }
            }
            if (diff) {
                sig = SigSpec::from_bits(bits);
                iter_changed = true;
            }
        };

        // Propagate aliases into all cell input ports and connection RHSs.
        for (auto& c : mod.cells) {
            for (auto& [pname, sig] : c.ports) {
                if (!is_output_port_name(c, pname)) {
                    rewrite_sig(sig);
                }
            }
        }
        for (auto& conn : mod.connections) {
            rewrite_sig(conn.rhs);
        }

        // 2.4. Word-level structural CSE, datapath resource sharing (`Mux(Op, Op)`), and
        //      wide-bus nested-Mux collapsing (runs pre-bitblast in `opt_clean_rtl`).
        if (cfg.word_level_share) {
            auto sig_has_formal_cut = [&](const SigSpec& s) -> bool {
                for (const auto& ch : s.chunks()) {
                    if (ch.is_wire() && mod.wires[*ch.wire].formal_cut) return true;
                }
                return false;
            };
            auto append_sig_key = [](std::vector<uint64_t>& out, const SigSpec& s) {
                auto bits = s.to_bits();
                out.push_back(bits.size());
                for (const auto& b : bits) {
                    if (b.is_const()) {
                        out.push_back((1ULL << 62) | static_cast<uint64_t>(b.constant));
                    } else {
                        out.push_back((static_cast<uint64_t>(*b.wire) << 24) |
                                      static_cast<uint64_t>(b.offset));
                    }
                }
            };

            // 2.4a. Word-level structural CSE (deduplicates identical Add/Sub/Mul/Cmp/Shift/
            //       bitwise/Mux cells before bit-blasting, including commutative & Gt/Ge duality).
            struct WordKey {
                uint16_t kind = 0;
                uint32_t y_width = 0;
                uint8_t sign_flags = 0;
                std::vector<uint64_t> bits;
                bool operator==(const WordKey&) const = default;
            };
            struct WordKeyHash {
                size_t operator()(const WordKey& k) const {
                    uint64_t h = (static_cast<uint64_t>(k.kind) << 32) ^
                                 (static_cast<uint64_t>(k.y_width) << 8) ^ k.sign_flags;
                    for (uint64_t v : k.bits) {
                        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                    }
                    return static_cast<size_t>(h);
                }
            };

            auto is_word_cse_kind = [](CellKind k) -> bool {
                switch (k) {
                    case CellKind::Not:
                    case CellKind::And:
                    case CellKind::Or:
                    case CellKind::Xor:
                    case CellKind::ReduceAnd:
                    case CellKind::ReduceOr:
                    case CellKind::ReduceXor:
                    case CellKind::LogicNot:
                    case CellKind::Add:
                    case CellKind::Sub:
                    case CellKind::Mul:
                    case CellKind::Shl:
                    case CellKind::Shr:
                    case CellKind::Ashr:
                    case CellKind::Eq:
                    case CellKind::Ne:
                    case CellKind::Lt:
                    case CellKind::Le:
                    case CellKind::Gt:
                    case CellKind::Ge:
                    case CellKind::Mux:
                    case CellKind::DynMux:
                        return true;
                    default:
                        return false;
                }
            };

            std::unordered_map<WordKey, SigSpec, WordKeyHash> seen_word;
            seen_word.reserve(mod.cells.size());
            std::vector<bool> word_cse_dead(mod.cells.size(), false);
            bool any_word_cse = false;

            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const Cell& c = mod.cells[ci];
                if (!is_word_cse_kind(c.kind) || !c.has_port("Y")) continue;
                const SigSpec& y = c.port("Y");
                if (sig_has_formal_cut(y)) continue;

                CellKind eff_kind = c.kind;
                SigSpec a = c.port("A");
                bool a_sgn = c.param_bool("A_SIGNED");
                bool has_b = c.has_port("B");
                SigSpec b = has_b ? c.port("B") : SigSpec{};
                bool b_sgn = has_b ? c.param_bool("B_SIGNED") : false;

                // Canonicalize Gt(a,b) -> Lt(b,a) and Ge(a,b) -> Le(b,a).
                if (eff_kind == CellKind::Gt) {
                    eff_kind = CellKind::Lt;
                    std::swap(a, b);
                    std::swap(a_sgn, b_sgn);
                } else if (eff_kind == CellKind::Ge) {
                    eff_kind = CellKind::Le;
                    std::swap(a, b);
                    std::swap(a_sgn, b_sgn);
                }

                // Canonicalize commutative binary ops.
                const bool commutative =
                    (eff_kind == CellKind::Add || eff_kind == CellKind::Mul ||
                     eff_kind == CellKind::Eq  || eff_kind == CellKind::Ne  ||
                     eff_kind == CellKind::And || eff_kind == CellKind::Or  ||
                     eff_kind == CellKind::Xor);
                WordKey wk;
                wk.kind    = static_cast<uint16_t>(eff_kind);
                wk.y_width = y.width();
                if (commutative && has_b) {
                    std::vector<uint64_t> ka, kb;
                    append_sig_key(ka, a);
                    append_sig_key(kb, b);
                    if (kb < ka || (kb == ka && b_sgn < a_sgn)) {
                        std::swap(ka, kb);
                        std::swap(a_sgn, b_sgn);
                    }
                    wk.bits = std::move(ka);
                    wk.bits.insert(wk.bits.end(), kb.begin(), kb.end());
                } else {
                    append_sig_key(wk.bits, a);
                    if (has_b) append_sig_key(wk.bits, b);
                    if (c.has_port("S")) append_sig_key(wk.bits, c.port("S"));
                }
                wk.sign_flags = static_cast<uint8_t>((a_sgn ? 1u : 0u) | (b_sgn ? 2u : 0u));

                auto [it, inserted] = seen_word.emplace(std::move(wk), y);
                if (!inserted) {
                    mod.connect(y, it->second);
                    word_cse_dead[ci] = true;
                    any_word_cse = true;
                    iter_changed = true;
                    ++stats.word_cse_merged;
                }
            }
            if (any_word_cse) {
                std::vector<Cell> kept;
                kept.reserve(mod.cells.size());
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (!word_cse_dead[ci]) kept.push_back(std::move(mod.cells[ci]));
                }
                mod.cells = std::move(kept);
                mod.rebuild_indices();
            }

            // 2.4b. Word-level nested-Mux collapsing & datapath Mux resource sharing:
            //   - Same-select collapse: `Mux(Mux(a0,a1,s), b, s) -> Mux(a0, b, s)`
            //   - Duplicate-branch collapse (W >= 4, single-use inner):
            //       `Mux(a, Mux(a, c, s2), s1) -> Mux(a, c, s1 & s2)`
            //       `Mux(a, Mux(c, a, s2), s1) -> Mux(a, c, s1 & ~s2)`
            //       `Mux(Mux(a, c, s2), c, s1) -> Mux(a, c, s1 | s2)`
            //       `Mux(Mux(c, a, s2), c, s1) -> Mux(a, c, s1 | ~s2)`
            //   - Datapath resource sharing (`Mux(Op(a0,b0), Op(a1,b1), s) -> Op(Mux(a0,a1,s), Mux(b0,b1,s))`)
            //     for single-use Add/Sub/Mul/Shift pairs (eliminates duplicate adders/shifters/multipliers!).
            std::unordered_map<WireId, size_t> full_wire_drv;
            full_wire_drv.reserve(mod.cells.size());
            std::vector<uint32_t> wire_use_cnt(mod.wires.size(), 0);

            auto single_full_wire = [&](const SigSpec& s) -> std::optional<WireId> {
                const auto& ch = s.chunks();
                if (ch.size() != 1 || !ch[0].is_wire()) return std::nullopt;
                const WireId w = *ch[0].wire;
                if (ch[0].offset != 0 || ch[0].width != mod.wires[w].width) return std::nullopt;
                return w;
            };

            for (const auto& w : mod.wires) {
                if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut || w.formal_cut) {
                    wire_use_cnt[w.id] += 2u; // treat ports & formal_cut as multi-use (protected)
                }
            }
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const Cell& c = mod.cells[ci];
                for (const auto& [pname, sig] : c.ports) {
                    if (is_output_port_name(c, pname)) {
                        if (pname == "Y") {
                            if (auto w = single_full_wire(sig)) full_wire_drv[*w] = ci;
                        }
                    } else {
                        for (const auto& ch : sig.chunks()) {
                            if (ch.is_wire()) ++wire_use_cnt[*ch.wire];
                        }
                    }
                }
            }
            for (const auto& conn : mod.connections) {
                for (const auto& ch : conn.rhs.chunks()) {
                    if (ch.is_wire()) ++wire_use_cnt[*ch.wire];
                }
            }

            auto is_trivial_inc_const = [](const SigSpec& s) -> bool {
                if (!s.is_const() || !s.as_const().is_fully_defined() || s.width() > 64) return false;
                uint64_t v = s.as_const().to_uint64();
                return v <= 1u;
            };

            // Track cells consumed as operands in this iteration so we never double-transform.
            std::vector<bool> consumed_src(mod.cells.size(), false);
            std::vector<Cell> extra_cells;
            const size_t orig_nc = mod.cells.size();

            auto emit_1bit_not = [&](const SigSpec& s) -> SigSpec {
                WireId w = mod.add_temp_wire("ws_not", 1);
                Cell nc;
                nc.name  = "_ws_not_" + std::to_string(mod.cells.size() + extra_cells.size()) + "_";
                nc.kind  = CellKind::Not;
                nc.ports = {{"A", s}, {"Y", mod.wire_sig(w)}};
                extra_cells.push_back(std::move(nc));
                return mod.wire_sig(w);
            };
            auto emit_1bit_bin = [&](CellKind k, const SigSpec& x, const SigSpec& y) -> SigSpec {
                WireId w = mod.add_temp_wire("ws_b", 1);
                Cell nc;
                nc.name  = "_ws_b_" + std::to_string(mod.cells.size() + extra_cells.size()) + "_";
                nc.kind  = k;
                nc.ports = {{"A", x}, {"B", y}, {"Y", mod.wire_sig(w)}};
                extra_cells.push_back(std::move(nc));
                return mod.wire_sig(w);
            };
            auto emit_word_mux = [&](const SigSpec& a, const SigSpec& b, const SigSpec& s) -> SigSpec {
                if (a == b) return a;
                WireId w = mod.add_temp_wire("ws_m", a.width());
                Cell nc;
                nc.name  = "_ws_m_" + std::to_string(mod.cells.size() + extra_cells.size()) + "_";
                nc.kind  = CellKind::Mux;
                nc.ports = {{"A", a}, {"B", b}, {"S", s}, {"Y", mod.wire_sig(w)}};
                extra_cells.push_back(std::move(nc));
                return mod.wire_sig(w);
            };

            // Minimum bus width for duplicate-branch Mux collapse: W >= 4 ensures we save >= 4
            // MUX2 cells for 1 AND/OR gate AND preserves single-bit register enable hierarchies.
            constexpr uint32_t kMinMuxCollapseWidth   = 4;
            // Minimum width for 0-shared-operand Add/Sub resource sharing: W >= 6 ensures the
            // eliminated adder area exceeds the 1 extra W-bit Mux introduced.
            constexpr uint32_t kMinUnsharedAddWidth   = 6;
            // Minimum width for Shift resource sharing (barrel shifter > muxes at >= 8 bits).
            constexpr uint32_t kMinSharedShiftWidth   = 8;

            for (size_t ci = 0; ci < orig_nc; ++ci) {
                Cell& mc = mod.cells[ci];
                if (mc.kind != CellKind::Mux || consumed_src[ci]) continue;
                const uint32_t mw = mc.port("Y").width();
                const SigSpec s1  = mc.port("S");
                if (s1.width() != 1) continue;

                // (1) Same-select & duplicate-branch nested-Mux collapsing.
                auto try_nested_mux = [&]() -> bool {
                    const SigSpec a1 = mc.port("A");
                    const SigSpec b1 = mc.port("B");
                    if (auto wb = single_full_wire(b1)) {
                        if (auto it = full_wire_drv.find(*wb);
                            it != full_wire_drv.end() && it->second != ci && !consumed_src[it->second]) {
                            const Cell& inner = mod.cells[it->second];
                            if (inner.kind == CellKind::Mux && inner.port("Y").width() == mw) {
                                const SigSpec ia = inner.port("A");
                                const SigSpec ib = inner.port("B");
                                const SigSpec s2 = inner.port("S");
                                if (s2 == s1) {
                                    // Mux(a1, Mux(ia, ib, s1), s1) -> Mux(a1, ib, s1)
                                    mc.ports["B"] = ib;
                                    ++stats.word_mux_collapsed;
                                    iter_changed = true;
                                    return true;
                                }
                                if (mw >= kMinMuxCollapseWidth && !mod.wires[*wb].formal_cut) {
                                    if (ia == a1) {
                                        // Mux(a1, Mux(a1, ib, s2), s1) -> Mux(a1, ib, s1 & s2)
                                        mc.ports["B"] = ib;
                                        mc.ports["S"] = emit_1bit_bin(CellKind::And, s1, s2);
                                        ++stats.word_mux_collapsed;
                                        iter_changed = true;
                                        return true;
                                    }
                                    if (ib == a1) {
                                        // Mux(a1, Mux(ia, a1, s2), s1) -> Mux(a1, ia, s1 & ~s2)
                                        mc.ports["B"] = ia;
                                        mc.ports["S"] = emit_1bit_bin(CellKind::And, s1, emit_1bit_not(s2));
                                        ++stats.word_mux_collapsed;
                                        iter_changed = true;
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                    if (auto wa = single_full_wire(a1)) {
                        if (auto it = full_wire_drv.find(*wa);
                            it != full_wire_drv.end() && it->second != ci && !consumed_src[it->second]) {
                            const Cell& inner = mod.cells[it->second];
                            if (inner.kind == CellKind::Mux && inner.port("Y").width() == mw) {
                                const SigSpec ia = inner.port("A");
                                const SigSpec ib = inner.port("B");
                                const SigSpec s2 = inner.port("S");
                                if (s2 == s1) {
                                    // Mux(Mux(ia, ib, s1), b1, s1) -> Mux(ia, b1, s1)
                                    mc.ports["A"] = ia;
                                    ++stats.word_mux_collapsed;
                                    iter_changed = true;
                                    return true;
                                }
                                if (mw >= kMinMuxCollapseWidth && !mod.wires[*wa].formal_cut) {
                                    if (ib == b1) {
                                        // Mux(Mux(ia, b1, s2), b1, s1) -> Mux(ia, b1, s1 | s2)
                                        mc.ports["A"] = ia;
                                        mc.ports["S"] = emit_1bit_bin(CellKind::Or, s1, s2);
                                        ++stats.word_mux_collapsed;
                                        iter_changed = true;
                                        return true;
                                    }
                                    if (ia == b1) {
                                        // Mux(Mux(b1, ib, s2), b1, s1) -> Mux(ib, b1, s1 | ~s2)
                                        mc.ports["A"] = ib;
                                        mc.ports["S"] = emit_1bit_bin(CellKind::Or, s1, emit_1bit_not(s2));
                                        ++stats.word_mux_collapsed;
                                        iter_changed = true;
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                    return false;
                };
                if (try_nested_mux()) continue;

                // (1b) Word-level algebraic datapath identities on single-use arithmetic muxes:
                //   - Clear-mux accumulate factoring: `Mux(Add(u, v), v, s) -> Add(Mux(u, 0, s), v)`
                //     (and symmetric forms). Moves the mux in parallel with `v` (e.g. a multiplier
                //     product `a*b`), freeing `v` to become single-use so `bitblast` fuses `a*b + acc`
                //     into ONE unified Booth+Dadda CSA + single CPA!
                //   - Conditional-negate canonicalization: `Mux(X, Sub(0, X), s) -> Add(Xor(X, {W{s}}), s)`
                //     (and inverted `Mux(Sub(0, X), X, s)`). Lowers standalone `abs(x)` to a single
                //     Kogge-Stone prefix-AND incrementer (`build_inc_dec`, zero mux after adder),
                //     and lets downstream `Add`/`Sub` CSA trees absorb conditional negates directly
                //     into the CSA bit heap with zero separate negator CPA!
                auto is_all_zero_const = [](const SigSpec& sig) -> bool {
                    if (!sig.is_const() || sig.empty()) return false;
                    for (Bit b : sig.as_const().bits) {
                        if (b != Bit::Zero) return false;
                    }
                    return true;
                };
                auto emit_word_xor_mask = [&](const SigSpec& x, const SigSpec& sel_bit) -> SigSpec {
                    std::vector<SigBit> mask_bits(x.width(), sel_bit.bit(0));
                    WireId xw = mod.add_temp_wire("cnxor", x.width());
                    Cell xc;
                    xc.name  = "_cnxor_" + std::to_string(mod.cells.size() + extra_cells.size()) + "_";
                    xc.kind  = CellKind::Xor;
                    xc.ports = {{"A", x}, {"B", SigSpec::from_bits(mask_bits)}, {"Y", mod.wire_sig(xw)}};
                    extra_cells.push_back(std::move(xc));
                    return mod.wire_sig(xw);
                };
                auto try_arith_mux_rewrite = [&]() -> bool {
                    // Check A = single-use Add/Sub, B = plain signal (and vice versa).
                    for (int side = 0; side < 2; ++side) {
                        const SigSpec& op_sig    = (side == 0) ? mc.port("A") : mc.port("B");
                        const SigSpec& plain_sig = (side == 0) ? mc.port("B") : mc.port("A");
                        auto ow = single_full_wire(op_sig);
                        if (!ow || wire_use_cnt[*ow] != 1u || mod.wires[*ow].formal_cut) continue;
                        auto dit = full_wire_drv.find(*ow);
                        if (dit == full_wire_drv.end() || dit->second == ci || consumed_src[dit->second]) {
                            continue;
                        }
                        const Cell& oc = mod.cells[dit->second];
                        if (oc.port("Y").width() != mw) continue;

                        // Clear-mux accumulate factoring: `Mux(Add(u, v), v, s1) -> Add(Mux(u, 0, s1), v)`
                        if (oc.kind == CellKind::Add && mw >= 4u) {
                            const SigSpec u = oc.port("A");
                            const SigSpec v = oc.port("B");
                            if (u.width() == mw && v.width() == mw && (u == plain_sig || v == plain_sig)) {
                                const SigSpec other = (u == plain_sig) ? v : u;
                                const SigSpec zero  = SigSpec::constant(0, mw);
                                SigSpec gated = (side == 0) ? emit_word_mux(other, zero, s1)
                                                            : emit_word_mux(zero, other, s1);
                                SigSpec orig_y = mc.port("Y");
                                mc.kind   = CellKind::Add;
                                mc.params = oc.params;
                                mc.ports  = {{"A", std::move(gated)}, {"B", plain_sig}, {"Y", std::move(orig_y)}};
                                consumed_src[dit->second] = true;
                                ++stats.word_mux_shared;
                                iter_changed = true;
                                return true;
                            }
                        }

                        // Conditional-negate: `Mux(X, Sub(0, X), s1) -> Add(Xor(X, {W{s1}}), zext(s1))`
                        // Minimum width 4 avoids touching tiny 1..3-bit control muxes where direct gates win.
                        constexpr uint32_t kMinCondNegWidth = 4u;
                        if (oc.kind == CellKind::Sub && mw >= kMinCondNegWidth &&
                            is_all_zero_const(oc.port("A")) && oc.port("B") == plain_sig) {
                            SigSpec eff_s  = (side == 1) ? s1 : emit_1bit_not(s1);
                            SigSpec x_inv  = emit_word_xor_mask(plain_sig, eff_s);
                            SigSpec cin_w  = eff_s.resized(mw, false);
                            SigSpec orig_y = mc.port("Y");
                            mc.kind   = CellKind::Add;
                            mc.params.clear();
                            mc.ports  = {{"A", std::move(x_inv)}, {"B", std::move(cin_w)}, {"Y", std::move(orig_y)}};
                            consumed_src[dit->second] = true;
                            ++stats.word_mux_shared;
                            iter_changed = true;
                            return true;
                        }
                    }
                    return false;
                };
                if (try_arith_mux_rewrite()) continue;

                // (1c) Word-level DynMux index hoisting (array-read factoring):
                //   Pulls wide shared table reads `T[i]` out of surrounding 2:1 muxes, priority
                //   chains (`mux_w = cond_k ? data_r[idx_k] : mux_w_prev`), and guarded trees:
                //     - Direct:   Mux(T[i0], T[i1], s)                   -> T[Mux(i0, i1, s)]
                //     - Guarded:  Mux(Mux(C, T[i0], v), T[i1], s)        -> Mux(C, T[Mux(i0, i1, s)], s | v)
                //       (plus all 3 symmetric select polarities)
                //     - Tree:     Mux(Mux(C, T[i0], v0), Mux(C, T[i1], v1), s)
                //                                                        -> Mux(C, T[Mux(i0, i1, s)], Mux(v0, v1, s))
                //   Replaces K duplicate wide N:1 array reads with ONE N:1 array read driven by
                //   a narrow log2(N)-bit selector mux (which step (3) then tree-balances!).
                auto emit_dynmux = [&](const SigSpec& table, const SigSpec& sel, uint32_t ew) -> SigSpec {
                    WireId w = mod.add_temp_wire("ws_dm", ew);
                    Cell nc;
                    nc.name  = "_ws_dm_" + std::to_string(mod.cells.size() + extra_cells.size()) + "_";
                    nc.kind  = CellKind::DynMux;
                    nc.ports = {{"A", table}, {"S", sel}, {"Y", mod.wire_sig(w)}};
                    extra_cells.push_back(std::move(nc));
                    return mod.wire_sig(w);
                };
                auto match_single_use_dynmux = [&](const SigSpec& sig) -> std::optional<size_t> {
                    auto w = single_full_wire(sig);
                    if (!w || wire_use_cnt[*w] != 1u || mod.wires[*w].formal_cut) return std::nullopt;
                    auto it = full_wire_drv.find(*w);
                    if (it == full_wire_drv.end() || it->second == ci || consumed_src[it->second]) {
                        return std::nullopt;
                    }
                    const Cell& dc = mod.cells[it->second];
                    if (dc.kind != CellKind::DynMux || dc.port("Y").width() != mw) return std::nullopt;
                    return it->second;
                };
                auto dynmux_hoist_profitable = [&](const Cell& dm) -> bool {
                    const uint32_t ew = dm.port("Y").width();
                    const uint32_t num_elems = (ew > 0) ? (dm.port("A").width() / ew) : 0u;
                    const uint32_t sw = dm.port("S").width();
                    // Eliminating one N-way ew-bit table read saves ~(N-1)*ew 2:1 muxes while
                    // adding one sw-bit index mux; requiring (ew >= 2 || N >= 4) and N*ew > sw
                    // ensures strict area savings even for narrow/small tables.
                    constexpr uint32_t kMinNarrowHoistElems = 4u;
                    return num_elems >= 2u && (ew >= 2u || num_elems >= kMinNarrowHoistElems) &&
                           static_cast<uint64_t>(num_elems) * ew > sw;
                };
                struct GuardedDynMux {
                    size_t inner_ci = 0;
                    size_t dm_ci    = 0;
                    SigSpec def_val;
                    SigSpec v_sig;
                    bool dm_on_b    = true; // true: Mux(def, dm, v); false: Mux(dm, def, v)
                };
                auto match_guarded_dynmux = [&](const SigSpec& sig, size_t forbid_ci) -> std::optional<GuardedDynMux> {
                    auto w = single_full_wire(sig);
                    if (!w || wire_use_cnt[*w] != 1u || mod.wires[*w].formal_cut) return std::nullopt;
                    auto it = full_wire_drv.find(*w);
                    if (it == full_wire_drv.end() || it->second == ci || it->second == forbid_ci ||
                        consumed_src[it->second]) {
                        return std::nullopt;
                    }
                    const Cell& inner = mod.cells[it->second];
                    if (inner.kind != CellKind::Mux || inner.port("Y").width() != mw ||
                        inner.port("S").width() != 1u) {
                        return std::nullopt;
                    }
                    if (auto dmb = match_single_use_dynmux(inner.port("B"));
                        dmb && *dmb != forbid_ci && *dmb != it->second) {
                        return GuardedDynMux{it->second, *dmb, inner.port("A"), inner.port("S"), true};
                    }
                    if (auto dma = match_single_use_dynmux(inner.port("A"));
                        dma && *dma != forbid_ci && *dma != it->second) {
                        return GuardedDynMux{it->second, *dma, inner.port("B"), inner.port("S"), false};
                    }
                    return std::nullopt;
                };

                auto try_dynmux_hoist = [&]() -> bool {
                    const SigSpec a1 = mc.port("A");
                    const SigSpec b1 = mc.port("B");
                    const SigSpec orig_y = mc.port("Y");

                    // Pattern A: Mux(DynMux(T, i0), DynMux(T, i1), s1) -> DynMux(T, Mux(i0, i1, s1))
                    auto dm_a = match_single_use_dynmux(a1);
                    auto dm_b = match_single_use_dynmux(b1);
                    if (dm_a && dm_b && *dm_a != *dm_b) {
                        const Cell& c0 = mod.cells[*dm_a];
                        const Cell& c1 = mod.cells[*dm_b];
                        if (c0.port("A") == c1.port("A") &&
                            c0.port("S").width() == c1.port("S").width() &&
                            dynmux_hoist_profitable(c0)) {
                            SigSpec new_s = emit_word_mux(c0.port("S"), c1.port("S"), s1);
                            mc.kind = CellKind::DynMux;
                            mc.params.clear();
                            mc.ports = {{"A", c0.port("A")}, {"S", std::move(new_s)}, {"Y", orig_y}};
                            consumed_src[*dm_a] = true;
                            consumed_src[*dm_b] = true;
                            ++stats.word_mux_shared;
                            iter_changed = true;
                            return true;
                        }
                    }

                    // Pattern B: Guarded priority chain (all 4 select polarities).
                    for (int outer_dm_side = 0; outer_dm_side < 2; ++outer_dm_side) {
                        const bool outer_dm_on_b = (outer_dm_side == 1);
                        const std::optional<size_t> outer_dm = outer_dm_on_b ? dm_b : dm_a;
                        if (!outer_dm) continue;
                        const SigSpec& other_sig = outer_dm_on_b ? a1 : b1;
                        auto guarded = match_guarded_dynmux(other_sig, *outer_dm);
                        if (!guarded) continue;

                        const Cell& dm_out = mod.cells[*outer_dm];
                        const Cell& dm_in  = mod.cells[guarded->dm_ci];
                        if (dm_out.port("A") != dm_in.port("A") ||
                            dm_out.port("S").width() != dm_in.port("S").width() ||
                            !dynmux_hoist_profitable(dm_out)) {
                            continue;
                        }

                        const SigSpec table = dm_out.port("A");
                        const SigSpec i_out = dm_out.port("S");
                        const SigSpec i_in  = dm_in.port("S");
                        SigSpec sel_idx = outer_dm_on_b
                                              ? emit_word_mux(i_in, i_out, s1)
                                              : emit_word_mux(i_out, i_in, s1);
                        SigSpec dm_merged = emit_dynmux(table, sel_idx, mw);

                        if (outer_dm_on_b && guarded->dm_on_b) {
                            mc.ports = {{"A", guarded->def_val},
                                        {"B", dm_merged},
                                        {"S", emit_1bit_bin(CellKind::Or, s1, guarded->v_sig)},
                                        {"Y", orig_y}};
                        } else if (outer_dm_on_b && !guarded->dm_on_b) {
                            mc.ports = {{"A", guarded->def_val},
                                        {"B", dm_merged},
                                        {"S", emit_1bit_bin(CellKind::Or, s1, emit_1bit_not(guarded->v_sig))},
                                        {"Y", orig_y}};
                        } else if (!outer_dm_on_b && guarded->dm_on_b) {
                            mc.ports = {{"A", guarded->def_val},
                                        {"B", dm_merged},
                                        {"S", emit_1bit_bin(CellKind::Or, emit_1bit_not(s1), guarded->v_sig)},
                                        {"Y", orig_y}};
                        } else {
                            mc.ports = {{"A", dm_merged},
                                        {"B", guarded->def_val},
                                        {"S", emit_1bit_bin(CellKind::And, s1, guarded->v_sig)},
                                        {"Y", orig_y}};
                        }
                        consumed_src[*outer_dm]       = true;
                        consumed_src[guarded->inner_ci] = true;
                        consumed_src[guarded->dm_ci]  = true;
                        ++stats.word_mux_shared;
                        iter_changed = true;
                        return true;
                    }

                    // Pattern C: Dual guarded tree sharing the same table T and default C.
                    auto ga = match_guarded_dynmux(a1, ci);
                    auto gb = match_guarded_dynmux(b1, ci);
                    if (ga && gb &&
                        ga->inner_ci != gb->inner_ci && ga->dm_ci != gb->dm_ci &&
                        ga->inner_ci != gb->dm_ci && ga->dm_ci != gb->inner_ci &&
                        ga->def_val == gb->def_val) {
                        const Cell& dm0 = mod.cells[ga->dm_ci];
                        const Cell& dm1 = mod.cells[gb->dm_ci];
                        if (dm0.port("A") == dm1.port("A") &&
                            dm0.port("S").width() == dm1.port("S").width() &&
                            dynmux_hoist_profitable(dm0)) {
                            SigSpec eff_v0 = ga->dm_on_b ? ga->v_sig : emit_1bit_not(ga->v_sig);
                            SigSpec eff_v1 = gb->dm_on_b ? gb->v_sig : emit_1bit_not(gb->v_sig);
                            SigSpec sel_idx = emit_word_mux(dm0.port("S"), dm1.port("S"), s1);
                            SigSpec valid   = emit_word_mux(eff_v0, eff_v1, s1);
                            SigSpec dm_merged = emit_dynmux(dm0.port("A"), sel_idx, mw);
                            mc.ports = {{"A", ga->def_val},
                                        {"B", dm_merged},
                                        {"S", valid},
                                        {"Y", orig_y}};
                            consumed_src[ga->inner_ci] = true;
                            consumed_src[ga->dm_ci]    = true;
                            consumed_src[gb->inner_ci] = true;
                            consumed_src[gb->dm_ci]    = true;
                            ++stats.word_mux_shared;
                            iter_changed = true;
                            return true;
                        }
                    }
                    return false;
                };
                if (try_dynmux_hoist()) continue;

                // (2) Datapath resource sharing: `Mux(Op(a0,b0), Op(a1,b1), s1) -> Op(Mux(a0,a1,s1), Mux(b0,b1,s1))`
                auto wa = single_full_wire(mc.port("A"));
                auto wb = single_full_wire(mc.port("B"));
                if (!wa || !wb || *wa == *wb) continue;
                if (wire_use_cnt[*wa] != 1u || wire_use_cnt[*wb] != 1u) continue;
                auto it0 = full_wire_drv.find(*wa);
                auto it1 = full_wire_drv.find(*wb);
                if (it0 == full_wire_drv.end() || it1 == full_wire_drv.end()) continue;
                const size_t i0 = it0->second;
                const size_t i1 = it1->second;
                if (i0 == i1 || i0 == ci || i1 == ci || consumed_src[i0] || consumed_src[i1]) continue;

                const Cell& c0 = mod.cells[i0];
                const Cell& c1 = mod.cells[i1];
                if (c0.kind != c1.kind) continue;
                const bool is_add_sub = (c0.kind == CellKind::Add || c0.kind == CellKind::Sub);
                const bool is_mul     = (c0.kind == CellKind::Mul);
                const bool is_shift   = (c0.kind == CellKind::Shl || c0.kind == CellKind::Shr ||
                                         c0.kind == CellKind::Ashr);
                if (!is_add_sub && !is_mul && !is_shift) continue;
                if (c0.port("Y").width() != mw || c1.port("Y").width() != mw) continue;
                if (c0.param_bool("A_SIGNED") != c1.param_bool("A_SIGNED") ||
                    c0.param_bool("B_SIGNED") != c1.param_bool("B_SIGNED")) {
                    continue;
                }

                SigSpec a0 = c0.port("A"), b0 = c0.port("B");
                SigSpec a1 = c1.port("A"), b1 = c1.port("B");
                // Align shared operand on commutative ops (Add, Mul).
                if ((c0.kind == CellKind::Add || is_mul) &&
                    a0 != a1 && b0 != b1 && (a0 == b1 || b0 == a1)) {
                    std::swap(a1, b1);
                }
                if (a0.width() != a1.width() || b0.width() != b1.width()) continue;

                const bool shared_a = (a0 == a1);
                const bool shared_b = (b0 == b1);

                bool profitable = false;
                if (is_add_sub) {
                    if (shared_a || shared_b) {
                        profitable = (mw >= 2u);
                    } else if (mw >= kMinUnsharedAddWidth &&
                               !is_trivial_inc_const(a0) && !is_trivial_inc_const(b0) &&
                               !is_trivial_inc_const(a1) && !is_trivial_inc_const(b1)) {
                        profitable = true;
                    }
                } else if (is_mul) {
                    profitable = (mw >= 4u) && !a0.is_const() && !b0.is_const() &&
                                 !a1.is_const() && !b1.is_const();
                } else if (is_shift) {
                    profitable = (mw >= kMinSharedShiftWidth) &&
                                 (shared_a || shared_b || (!b0.is_const() && !b1.is_const()));
                }
                if (!profitable) continue;

                SigSpec new_a = shared_a ? a0 : emit_word_mux(a0, a1, s1);
                SigSpec new_b = shared_b ? b0 : emit_word_mux(b0, b1, s1);
                SigSpec orig_y = mc.port("Y");
                mc.kind   = c0.kind;
                mc.params = c0.params;
                mc.ports  = {{"A", std::move(new_a)}, {"B", std::move(new_b)}, {"Y", std::move(orig_y)}};
                consumed_src[i0] = true;
                consumed_src[i1] = true;
                ++stats.word_mux_shared;
                iter_changed = true;
            }

            if (!extra_cells.empty()) {
                for (auto& ec : extra_cells) {
                    ec.id = static_cast<CellId>(mod.cells.size());
                    mod.cells.push_back(std::move(ec));
                }
                mod.rebuild_indices();
            }

            // (3) Word-level Priority-Mux Chain Tree Balancing (`O(N) -> O(log2 N)` depth).
            //     Detects maximal linear priority chains (`m_k = s_k ? v_k : m_{k-1}`, e.g.
            //     for-loop CLZ/CTZ/LZD/priority-encoders of length >= 6) and rebuilds them as
            //     an exact divide-and-conquer binary tree `(val_H, any_H) + (val_L, any_L) ->
            //     (any_H ? val_H : val_L, any_L | any_H)`. Preserves exact mux count (`N-1`)
            //     while slashing depth from 16..64 serial muxes down to 4..6 levels!
            if (!iter_changed && !ran_pri_mux_balance) {
                ran_pri_mux_balance = true;
                constexpr size_t kMinPriMuxChainLen = 6u; // only balance genuine >=6-stage linear chains

                std::unordered_map<WireId, size_t> pm_drv;
                std::vector<uint32_t> pm_uses(mod.wires.size(), 0u);
                for (const auto& w : mod.wires) {
                    if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut || w.formal_cut) {
                        pm_uses[w.id] += 2u;
                    }
                }
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    const auto& c = mod.cells[ci];
                    for (const auto& [pname, sig] : c.ports) {
                        if (is_output_port_name(c, pname)) {
                            if (pname == "Y") {
                                if (auto w = single_full_wire(sig)) {
                                    auto [it, ins] = pm_drv.emplace(*w, ci);
                                    if (!ins) it->second = mod.cells.size(); // multi-driven
                                }
                            }
                        } else {
                            for (const auto& ch : sig.chunks()) {
                                if (ch.is_wire() && *ch.wire < pm_uses.size()) ++pm_uses[*ch.wire];
                            }
                        }
                    }
                }
                for (const auto& conn : mod.connections) {
                    for (const auto& ch : conn.rhs.chunks()) {
                        if (ch.is_wire() && *ch.wire < pm_uses.size()) ++pm_uses[*ch.wire];
                    }
                    for (const auto& ch : conn.lhs.chunks()) {
                        if (ch.is_wire()) pm_drv[*ch.wire] = mod.cells.size();
                    }
                }

                // Helper: return the unique single-use child Mux predecessor of `ci` along A or B.
                struct PriLink {
                    size_t child_ci = 0;
                    SigSpec val;
                    SigSpec sel;
                    bool inv_sel = false;
                };
                auto find_pri_pred = [&](size_t ci) -> std::optional<PriLink> {
                    const Cell& mc = mod.cells[ci];
                    if (mc.kind != CellKind::Mux) return std::nullopt;
                    const SigSpec s = mc.port("S");
                    if (s.width() != 1) return std::nullopt;
                    const uint32_t mw = mc.port("Y").width();
                    // Prefer A as fallback (`S ? B : prev`) first; also handle inverted (`S ? prev : A`).
                    if (auto wa = single_full_wire(mc.port("A"))) {
                        if (*wa < pm_uses.size() && pm_uses[*wa] == 1u) {
                            auto dit = pm_drv.find(*wa);
                            if (dit != pm_drv.end() && dit->second < mod.cells.size() &&
                                dit->second != ci &&
                                mod.cells[dit->second].kind == CellKind::Mux &&
                                mod.cells[dit->second].port("Y").width() == mw &&
                                mod.cells[dit->second].port("S").width() == 1) {
                                return PriLink{dit->second, mc.port("B"), s, false};
                            }
                        }
                    }
                    if (auto wb = single_full_wire(mc.port("B"))) {
                        if (*wb < pm_uses.size() && pm_uses[*wb] == 1u) {
                            auto dit = pm_drv.find(*wb);
                            if (dit != pm_drv.end() && dit->second < mod.cells.size() &&
                                dit->second != ci &&
                                mod.cells[dit->second].kind == CellKind::Mux &&
                                mod.cells[dit->second].port("Y").width() == mw &&
                                mod.cells[dit->second].port("S").width() == 1) {
                                return PriLink{dit->second, mc.port("A"), s, true};
                            }
                        }
                    }
                    return std::nullopt;
                };

                std::vector<bool> is_child_mux(mod.cells.size(), false);
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (auto lk = find_pri_pred(ci)) is_child_mux[lk->child_ci] = true;
                }

                std::vector<Cell> bal_cells;
                auto add_pm_not = [&](const SigSpec& s) -> SigSpec {
                    WireId w = mod.add_temp_wire("pm_not", 1);
                    Cell nc;
                    nc.name  = "_pm_not_" + std::to_string(mod.cells.size() + bal_cells.size()) + "_";
                    nc.kind  = CellKind::Not;
                    nc.ports = {{"A", s}, {"Y", mod.wire_sig(w)}};
                    bal_cells.push_back(std::move(nc));
                    return mod.wire_sig(w);
                };
                auto add_pm_or = [&](const SigSpec& a, const SigSpec& b) -> SigSpec {
                    WireId w = mod.add_temp_wire("pm_or", 1);
                    Cell nc;
                    nc.name  = "_pm_or_" + std::to_string(mod.cells.size() + bal_cells.size()) + "_";
                    nc.kind  = CellKind::Or;
                    nc.ports = {{"A", a}, {"B", b}, {"Y", mod.wire_sig(w)}};
                    bal_cells.push_back(std::move(nc));
                    return mod.wire_sig(w);
                };
                auto add_pm_mux = [&](const SigSpec& a, const SigSpec& b, const SigSpec& s) -> SigSpec {
                    if (a == b) return a;
                    WireId w = mod.add_temp_wire("pm_m", a.width());
                    Cell nc;
                    nc.name  = "_pm_m_" + std::to_string(mod.cells.size() + bal_cells.size()) + "_";
                    nc.kind  = CellKind::Mux;
                    nc.ports = {{"A", a}, {"B", b}, {"S", s}, {"Y", mod.wire_sig(w)}};
                    bal_cells.push_back(std::move(nc));
                    return mod.wire_sig(w);
                };

                for (size_t root_ci = 0; root_ci < mod.cells.size(); ++root_ci) {
                    if (is_child_mux[root_ci] || mod.cells[root_ci].kind != CellKind::Mux) continue;
                    struct PriItem { SigSpec val; SigSpec sel; bool inv_sel = false; };
                    std::vector<PriItem> rev_items;
                    std::unordered_set<size_t> visited;
                    size_t cur_ci = root_ci;
                    visited.insert(cur_ci);
                    while (auto lk = find_pri_pred(cur_ci)) {
                        if (!visited.insert(lk->child_ci).second) break;
                        rev_items.push_back(PriItem{lk->val, lk->sel, lk->inv_sel});
                        cur_ci = lk->child_ci;
                    }
                    // Include the leaf mux `cur_ci` itself (`A` = default, `B` = item 0, `S` = sel 0).
                    const Cell& leaf_mc = mod.cells[cur_ci];
                    if (leaf_mc.kind != CellKind::Mux || leaf_mc.port("S").width() != 1) continue;
                    rev_items.push_back(PriItem{leaf_mc.port("B"), leaf_mc.port("S"), false});
                    if (rev_items.size() < kMinPriMuxChainLen) continue;

                    const SigSpec default_val = leaf_mc.port("A");
                    std::reverse(rev_items.begin(), rev_items.end());
                    // Materialize any inverted selects once.
                    for (auto& it : rev_items) {
                        if (it.inv_sel) {
                            it.sel     = add_pm_not(it.sel);
                            it.inv_sel = false;
                        }
                    }

                    auto build_pri_tree = [&](size_t lo, size_t hi,
                                              auto& self) -> std::pair<SigSpec, SigSpec> {
                        if (lo == hi) {
                            return {rev_items[lo].val, rev_items[lo].sel};
                        }
                        const size_t mid = lo + (hi - lo) / 2;
                        auto [val_l, any_l] = self(lo, mid, self);
                        auto [val_h, any_h] = self(mid + 1, hi, self);
                        SigSpec merged_val  = add_pm_mux(val_l, val_h, any_h);
                        SigSpec merged_any  = add_pm_or(any_l, any_h);
                        return {merged_val, merged_any};
                    };

                    auto [val_tree, any_tree] = build_pri_tree(0, rev_items.size() - 1, build_pri_tree);
                    Cell& rmc = mod.cells[root_ci];
                    rmc.ports["A"] = default_val;
                    rmc.ports["B"] = val_tree;
                    rmc.ports["S"] = any_tree;
                    iter_changed   = true;
                }

                if (!bal_cells.empty()) {
                    for (auto& bc : bal_cells) {
                        bc.id = static_cast<CellId>(mod.cells.size());
                        mod.cells.push_back(std::move(bc));
                    }
                    mod.rebuild_indices();
                }
            }
        }

        // 2.45. 1-bit conditional-XOR GMux peephole:
        //   - `GMux(A, ~A, S) -> GXor(A, S)` and `GMux(~B, B, S) -> GXnor(B, S)`
        //   - `GMux(A, A^C, S) -> GXor(A, S & C)` and `GMux(B^C, B, S) -> GXor(B, ~S & C)`
        // Collapses conditional constant/variable XOR loops (`if (d[i]) syn ^= code;` in
        // BCH/ECC/CRC/LFSR/scramblers) from O(N)-deep GMux chains into pure GXor DAGs so
        // Step 4's GF(2) XOR-cone balancer flattens them to O(log2 N) depth!
        if (!cfg.word_level_share && !has_target_cells && mod.processes.empty()) {
            auto gm_bit_code = [](const SigBit& b) -> uint64_t {
                if (b.is_const()) return (1ULL << 62) | static_cast<uint64_t>(b.constant);
                return (static_cast<uint64_t>(*b.wire) << 24) | static_cast<uint64_t>(b.offset);
            };
            std::unordered_map<uint64_t, SigBit> not_src;
            std::unordered_map<uint64_t, std::pair<SigBit, SigBit>> xor_src;
            not_src.reserve(mod.cells.size() / 8 + 16);
            xor_src.reserve(mod.cells.size() / 8 + 16);
            for (const auto& c : mod.cells) {
                if (c.arith_src_id != 0) continue;
                if (c.kind == CellKind::GNot && c.port("Y").width() == 1) {
                    SigBit yb = c.port("Y").bit(0);
                    if (yb.is_wire() && !mod.wires[*yb.wire].formal_cut) {
                        not_src[gm_bit_code(yb)] = c.port("A").bit(0);
                    }
                } else if (c.kind == CellKind::GXor && c.port("Y").width() == 1) {
                    SigBit yb = c.port("Y").bit(0);
                    if (yb.is_wire() && !mod.wires[*yb.wire].formal_cut) {
                        xor_src[gm_bit_code(yb)] = {c.port("A").bit(0), c.port("B").bit(0)};
                    }
                }
            }
            std::vector<Cell> extra_gmux_cells;
            for (auto& c : mod.cells) {
                if (c.kind != CellKind::GMux || c.arith_src_id != 0 || c.port("Y").width() != 1) {
                    continue;
                }
                const SigBit a = c.port("A").bit(0);
                const SigBit b = c.port("B").bit(0);
                const SigBit s = c.port("S").bit(0);
                const SigSpec y = c.port("Y");

                if (b.is_wire()) {
                    if (auto it = not_src.find(gm_bit_code(b)); it != not_src.end() && it->second == a) {
                        c.kind  = CellKind::GXor;
                        c.ports = {{"A", SigSpec(a)}, {"B", SigSpec(s)}, {"Y", y}};
                        iter_changed = true;
                        continue;
                    }
                    if (auto it = xor_src.find(gm_bit_code(b)); it != xor_src.end()) {
                        std::optional<SigBit> other;
                        if (it->second.first == a) other = it->second.second;
                        else if (it->second.second == a) other = it->second.first;
                        if (other) {
                            WireId aw = mod.add_temp_wire("cxand", 1);
                            Cell ac;
                            ac.name  = "_cxand_" + std::to_string(mod.cells.size() + extra_gmux_cells.size()) + "_";
                            ac.kind  = CellKind::GAnd;
                            ac.ports = {{"A", SigSpec(s)}, {"B", SigSpec(*other)}, {"Y", mod.wire_sig(aw)}};
                            extra_gmux_cells.push_back(std::move(ac));
                            c.kind  = CellKind::GXor;
                            c.ports = {{"A", SigSpec(a)}, {"B", mod.wire_sig(aw)}, {"Y", y}};
                            iter_changed = true;
                            continue;
                        }
                    }
                }
                if (a.is_wire()) {
                    if (auto it = not_src.find(gm_bit_code(a)); it != not_src.end() && it->second == b) {
                        c.kind  = CellKind::GXnor;
                        c.ports = {{"A", SigSpec(b)}, {"B", SigSpec(s)}, {"Y", y}};
                        iter_changed = true;
                        continue;
                    }
                    if (auto it = xor_src.find(gm_bit_code(a)); it != xor_src.end()) {
                        std::optional<SigBit> other;
                        if (it->second.first == b) other = it->second.second;
                        else if (it->second.second == b) other = it->second.first;
                        if (other) {
                            WireId nw = mod.add_temp_wire("cxns", 1);
                            Cell nc;
                            nc.name  = "_cxns_" + std::to_string(mod.cells.size() + extra_gmux_cells.size()) + "_";
                            nc.kind  = CellKind::GNot;
                            nc.ports = {{"A", SigSpec(s)}, {"Y", mod.wire_sig(nw)}};
                            extra_gmux_cells.push_back(std::move(nc));

                            WireId aw = mod.add_temp_wire("cxand", 1);
                            Cell ac;
                            ac.name  = "_cxand_" + std::to_string(mod.cells.size() + extra_gmux_cells.size()) + "_";
                            ac.kind  = CellKind::GAnd;
                            ac.ports = {{"A", mod.wire_sig(nw)}, {"B", SigSpec(*other)}, {"Y", mod.wire_sig(aw)}};
                            extra_gmux_cells.push_back(std::move(ac));

                            c.kind  = CellKind::GXor;
                            c.ports = {{"A", SigSpec(b)}, {"B", mod.wire_sig(aw)}, {"Y", y}};
                            iter_changed = true;
                            continue;
                        }
                    }
                }
            }
            if (!extra_gmux_cells.empty()) {
                for (auto& ec : extra_gmux_cells) {
                    ec.id = static_cast<CellId>(mod.cells.size());
                    mod.cells.push_back(std::move(ec));
                }
                mod.rebuild_indices();
            }
        }

        // 2.5. Structural bit-level combinational CSE + OPT-1215 equivalent/duplicate DFF merging.
        if (cfg.merge_equiv_dffs) {
            // 2.5a. Hash-cons identical 1-bit generic combinational gates so duplicate cones
            //       feeding parallel registers share the exact same SigBit before OPT-1215.
            auto sigbit_code = [](const SigBit& b) -> uint64_t {
                if (b.is_const()) return (1ULL << 62) | static_cast<uint64_t>(b.constant);
                return (static_cast<uint64_t>(*b.wire) << 24) | static_cast<uint64_t>(b.offset);
            };
            struct GateKey {
                uint8_t kind = 0;
                uint64_t a = 0;
                uint64_t b = 0;
                uint64_t s = 0;
                bool operator==(const GateKey&) const = default;
            };
            struct GateKeyHash {
                size_t operator()(const GateKey& k) const {
                    uint64_t h = k.kind * 0x9E3779B97F4A7C15ULL;
                    h ^= k.a + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                    h ^= k.b + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                    h ^= k.s + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                    return static_cast<size_t>(h);
                }
            };
            std::unordered_map<GateKey, SigBit, GateKeyHash> seen_gates;
            seen_gates.reserve(mod.cells.size());
            std::vector<bool> cse_removed(mod.cells.size(), false);
            bool any_cse = false;
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const auto& c = mod.cells[ci];
                bool eligible = false;
                GateKey gk;
                gk.kind = static_cast<uint8_t>(c.kind);
                if (c.kind == CellKind::GNot && c.port("Y").width() == 1) {
                    gk.a = sigbit_code(c.port("A").bit(0));
                    eligible = true;
                } else if ((c.kind == CellKind::GAnd || c.kind == CellKind::GNand ||
                            c.kind == CellKind::GOr  || c.kind == CellKind::GNor  ||
                            c.kind == CellKind::GXor || c.kind == CellKind::GXnor) &&
                           c.port("Y").width() == 1) {
                    uint64_t ca = sigbit_code(c.port("A").bit(0));
                    uint64_t cb = sigbit_code(c.port("B").bit(0));
                    if (ca > cb) std::swap(ca, cb);
                    gk.a = ca;
                    gk.b = cb;
                    eligible = true;
                } else if (c.kind == CellKind::GMux && c.port("Y").width() == 1) {
                    gk.a = sigbit_code(c.port("A").bit(0));
                    gk.b = sigbit_code(c.port("B").bit(0));
                    gk.s = sigbit_code(c.port("S").bit(0));
                    eligible = true;
                }
                if (eligible) {
                    SigBit ybit = c.port("Y").bit(0);
                    auto [it, inserted] = seen_gates.emplace(gk, ybit);
                    if (!inserted) {
                        mod.connect(c.port("Y"), SigSpec(it->second));
                        cse_removed[ci] = true;
                        any_cse = true;
                        iter_changed = true;
                    }
                }
            }
            if (any_cse) {
                std::vector<Cell> cse_kept;
                cse_kept.reserve(mod.cells.size());
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (!cse_removed[ci]) cse_kept.push_back(std::move(mod.cells[ci]));
                }
                mod.cells = std::move(cse_kept);
                mod.rebuild_indices();
            }

            // 2.5b. OPT-1215: Merge provably equivalent / duplicate 1-bit flip-flops.
            //   - All flops (GDff / GAdff / GSdff): direct D1 == D2 with identical clock/reset.
            //   - Reset-matched GAdff (known 0/1 ARST_VALUE): also canonicalize self-holding
            //     enable muxes `GMux(Q, din, en)` and sync-reset+enable wrappers!
            std::unordered_map<SigBitKey, const Cell*, SigBitKeyHash> bit_drv;
            bit_drv.reserve(mod.cells.size());
            for (const auto& cell : mod.cells) {
                if (cell.kind == CellKind::GMux || cell.kind == CellKind::GAnd ||
                    cell.kind == CellKind::GOr) {
                    const SigSpec& y = cell.port("Y");
                    if (y.width() == 1 && y.bit(0).is_wire()) {
                        bit_drv[SigBitKey{*y.bit(0).wire, y.bit(0).offset}] = &cell;
                    }
                }
            }

            struct DffKey {
                uint8_t kind = 0;
                uint8_t flags = 0; // bit0: clk_pol, bit1: arst_pol, bit2: arst_val, bit3: srst_pol, bit4: srst_val
                uint8_t d_mode = 0; // 0: direct D, 1: en_mux(selfQ, din, en), 2: srst(en_mux(selfQ, din, en))
                uint8_t aux_flags = 0; // bit0: en_pol, bit1: srst2_pol, bit2: srst2_val
                uint64_t clk = 0;
                uint64_t arst = 0;
                uint64_t srst = 0;
                uint64_t d_sig = 0;
                uint64_t en_sig = 0;
                uint64_t srst2_sig = 0;
                bool operator==(const DffKey&) const = default;
            };
            struct DffKeyHash {
                size_t operator()(const DffKey& k) const {
                    uint64_t h = (static_cast<uint64_t>(k.kind) << 24) ^
                                 (static_cast<uint64_t>(k.flags) << 16) ^
                                 (static_cast<uint64_t>(k.d_mode) << 8) ^
                                 static_cast<uint64_t>(k.aux_flags);
                    auto mix = [&](uint64_t v) {
                        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                    };
                    mix(k.clk); mix(k.arst); mix(k.srst);
                    mix(k.d_sig); mix(k.en_sig); mix(k.srst2_sig);
                    return static_cast<size_t>(h);
                }
            };

            auto extract_reg_info = [&](const SigBit& qb,
                                        std::string& rtl_out,
                                        uint32_t& bit_out,
                                        uint32_t& width_out,
                                        std::vector<int32_t>& dims_out) {
                const Wire& qw = mod.wires[*qb.wire];
                dims_out.clear();
                if (!qw.dims.empty()) {
                    dims_out.resize(qw.dims.size());
                    uint32_t rem = qb.offset;
                    for (int d = static_cast<int>(qw.dims.size()) - 1; d >= 0; --d) {
                        const uint32_t sz = std::max<uint32_t>(1u, qw.dims[d].size());
                        const uint32_t pos = rem % sz;
                        rem /= sz;
                        dims_out[d] = qw.dims[d].index_from_pos(pos);
                    }
                } else if (qw.width > 1) {
                    dims_out.push_back(static_cast<int32_t>(qb.offset));
                }
                rtl_out   = !qw.rtl_hier_name.empty() ? qw.rtl_hier_name
                                                      : formal::flattened_to_hier_path(qw.name);
                bit_out   = qb.offset;
                width_out = qw.width;
            };

            // Helper: match `GMux(qbit, din, en)` (pol=1) or `GMux(din, qbit, en)` (pol=0).
            auto match_self_en_mux = [&](const SigBit& sig, const SigBit& qbit,
                                         SigBit& din_out, SigBit& en_out, bool& en_pol_out) -> bool {
                if (!sig.is_wire()) return false;
                auto it = bit_drv.find(SigBitKey{*sig.wire, sig.offset});
                if (it == bit_drv.end() || it->second->kind != CellKind::GMux) return false;
                const Cell& mc = *it->second;
                SigBit a = mc.port("A").bit(0);
                SigBit b = mc.port("B").bit(0);
                SigBit s = mc.port("S").bit(0);
                if (a == qbit && b != qbit) {
                    din_out = b; en_out = s; en_pol_out = true; return true;
                }
                if (b == qbit && a != qbit) {
                    din_out = a; en_out = s; en_pol_out = false; return true;
                }
                return false;
            };

            struct KeptInfo {
                SigBit qbit;
                uint32_t merge_count = 0;
            };
            std::unordered_map<DffKey, KeptInfo, DffKeyHash> seen_dffs;
            seen_dffs.reserve(mod.cells.size() / 4 + 16);

            std::vector<bool> dff_removed(mod.cells.size(), false);
            bool any_merged = false;

            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const auto& c = mod.cells[ci];
                if (c.kind != CellKind::GDff && c.kind != CellKind::GAdff &&
                    c.kind != CellKind::GSdff) {
                    continue;
                }
                const SigSpec& qsig = c.port("Q");
                const SigSpec& dsig = c.port("D");
                const SigSpec& csig = c.port("CLK");
                if (qsig.width() != 1 || dsig.width() != 1 || csig.width() != 1 ||
                    !qsig.bit(0).is_wire()) {
                    continue;
                }

                const SigBit qbit = qsig.bit(0);
                const SigBit dbit = dsig.bit(0);
                if (dbit == qbit) continue;

                DffKey dk;
                dk.kind = static_cast<uint8_t>(c.kind);
                if (c.param_bool("CLK_POLARITY", true)) dk.flags |= 1u;
                dk.clk = sigbit_code(csig.bit(0));

                bool has_known_arst = false;
                if (c.kind == CellKind::GAdff) {
                    if (!c.has_port("ARST") || !c.has_param("ARST_VALUE")) continue;
                    const auto& rv = c.params.at("ARST_VALUE").bits;
                    if (rv.empty() || (rv[0] != Bit::Zero && rv[0] != Bit::One)) continue;
                    if (c.param_bool("ARST_POLARITY", true)) dk.flags |= 2u;
                    if (rv[0] == Bit::One) dk.flags |= 4u;
                    dk.arst = sigbit_code(c.port("ARST").bit(0));
                    has_known_arst = true;
                } else if (c.kind == CellKind::GSdff) {
                    if (!c.has_port("SRST") || !c.has_param("SRST_VALUE")) continue;
                    const auto& rv = c.params.at("SRST_VALUE").bits;
                    if (rv.empty() || (rv[0] != Bit::Zero && rv[0] != Bit::One)) continue;
                    if (c.param_bool("SRST_POLARITY", true)) dk.flags |= 8u;
                    if (rv[0] == Bit::One) dk.flags |= 16u;
                    dk.srst = sigbit_code(c.port("SRST").bit(0));
                }

                // Canonicalize D expression.
                dk.d_mode = 0;
                dk.d_sig  = sigbit_code(dbit);
                if (has_known_arst && dbit.is_wire()) {
                    SigBit din, en;
                    bool en_pol = true;
                    if (match_self_en_mux(dbit, qbit, din, en, en_pol)) {
                        dk.d_mode    = 1;
                        dk.d_sig     = sigbit_code(din);
                        dk.en_sig    = sigbit_code(en);
                        dk.aux_flags = en_pol ? 1u : 0u;
                    } else if (auto dit = bit_drv.find(SigBitKey{*dbit.wire, dbit.offset});
                               dit != bit_drv.end()) {
                        const Cell& dc = *dit->second;
                        if (dc.kind == CellKind::GMux) {
                            SigBit ma = dc.port("A").bit(0);
                            SigBit mb = dc.port("B").bit(0);
                            SigBit ms = dc.port("S").bit(0);
                            if (mb.is_const() && (mb.constant == Bit::Zero || mb.constant == Bit::One) &&
                                match_self_en_mux(ma, qbit, din, en, en_pol)) {
                                dk.d_mode    = 2;
                                dk.d_sig     = sigbit_code(din);
                                dk.en_sig    = sigbit_code(en);
                                dk.srst2_sig = sigbit_code(ms);
                                dk.aux_flags = (en_pol ? 1u : 0u) | 2u |
                                               (mb.constant == Bit::One ? 4u : 0u);
                            } else if (ma.is_const() && (ma.constant == Bit::Zero || ma.constant == Bit::One) &&
                                       match_self_en_mux(mb, qbit, din, en, en_pol)) {
                                dk.d_mode    = 2;
                                dk.d_sig     = sigbit_code(din);
                                dk.en_sig    = sigbit_code(en);
                                dk.srst2_sig = sigbit_code(ms);
                                dk.aux_flags = (en_pol ? 1u : 0u) |
                                               (ma.constant == Bit::One ? 4u : 0u);
                            }
                        } else if (dc.kind == CellKind::GAnd) {
                            SigBit ma = dc.port("A").bit(0);
                            SigBit mb = dc.port("B").bit(0);
                            if (match_self_en_mux(ma, qbit, din, en, en_pol)) {
                                dk.d_mode    = 2;
                                dk.d_sig     = sigbit_code(din);
                                dk.en_sig    = sigbit_code(en);
                                dk.srst2_sig = sigbit_code(mb);
                                dk.aux_flags = (en_pol ? 1u : 0u); // active-low srst to 0
                            } else if (match_self_en_mux(mb, qbit, din, en, en_pol)) {
                                dk.d_mode    = 2;
                                dk.d_sig     = sigbit_code(din);
                                dk.en_sig    = sigbit_code(en);
                                dk.srst2_sig = sigbit_code(ma);
                                dk.aux_flags = (en_pol ? 1u : 0u);
                            }
                        }
                    }
                }

                // Cap fanout per canonical flop to 32 merged duplicates to avoid congestion spikes.
                auto [it, inserted] = seen_dffs.emplace(dk, KeptInfo{qbit, 0});
                if (!inserted && it->second.qbit != qbit && it->second.merge_count < 32u) {
                    if (guidance) {
                        formal::RegMergeEvent ev;
                        extract_reg_info(qbit, ev.from_rtl_hier_name, ev.from_bit_index,
                                         ev.from_width, ev.from_dim_indices);
                        extract_reg_info(it->second.qbit, ev.to_rtl_hier_name, ev.to_bit_index,
                                         ev.to_width, ev.to_dim_indices);
                        guidance->reg_merges.push_back(std::move(ev));
                    }
                    mod.connect(qsig, SigSpec(it->second.qbit));
                    ++it->second.merge_count;
                    ++stats.merged_dffs_removed;
                    dff_removed[ci] = true;
                    any_merged = true;
                    iter_changed = true;
                }
            }
            if (any_merged) {
                std::vector<Cell> dff_kept;
                dff_kept.reserve(mod.cells.size());
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (!dff_removed[ci]) dff_kept.push_back(std::move(mod.cells[ci]));
                }
                mod.cells = std::move(dff_kept);
                mod.rebuild_indices();
            }
        }

        // 3. Dead cell elimination: linear O(B + E) bit-level backward cone-of-influence (COI)
        //    BFS from primary outputs / blackbox instances (Synopsys DC OPT-1207).
        //    Tracking liveness per individual wire bit (rather than per whole WireId) allows
        //    unobservable upper bits of wide buses (e.g. unused MSBs of 64-bit address registers
        //    and their upstream arithmetic cones) to be swept cleanly even when lower bits of
        //    the same multi-bit wire are live.
        const size_t nw = mod.wires.size();
        const size_t nc = mod.cells.size();
        const size_t nconn = mod.connections.size();

        std::vector<uint32_t> wire_bit_base(nw + 1, 0);
        for (size_t i = 0; i < nw; ++i) {
            wire_bit_base[i + 1] = wire_bit_base[i] + mod.wires[i].width;
        }
        const uint32_t total_bits = wire_bit_base[nw];

        auto bit_id = [&](WireId wid, uint32_t off) -> uint32_t {
            if (wid >= nw || off >= mod.wires[wid].width) return UINT32_MAX;
            return wire_bit_base[wid] + off;
        };

        // CSR index: bit -> cells whose output ports drive this bit.
        std::vector<uint32_t> cell_out_off(total_bits + 1, 0);
        for (size_t i = 0; i < nc; ++i) {
            const auto& c = mod.cells[i];
            for (const auto& [pname, sig] : c.ports) {
                if (!is_output_port_name(c, pname)) continue;
                for (const auto& ch : sig.chunks()) {
                    if (!ch.is_wire()) continue;
                    const WireId wid = *ch.wire;
                    if (wid >= nw) continue;
                    const uint32_t wlen = mod.wires[wid].width;
                    const uint32_t base = wire_bit_base[wid];
                    for (uint32_t k = 0; k < ch.width; ++k) {
                        const uint32_t off = ch.offset + k;
                        if (off < wlen) ++cell_out_off[base + off + 1];
                    }
                }
            }
        }
        for (uint32_t b = 0; b < total_bits; ++b) {
            cell_out_off[b + 1] += cell_out_off[b];
        }
        std::vector<uint32_t> cell_out_csr(cell_out_off[total_bits]);
        {
            std::vector<uint32_t> cur = cell_out_off;
            for (size_t i = 0; i < nc; ++i) {
                const auto& c = mod.cells[i];
                for (const auto& [pname, sig] : c.ports) {
                    if (!is_output_port_name(c, pname)) continue;
                    for (const auto& ch : sig.chunks()) {
                        if (!ch.is_wire()) continue;
                        const WireId wid = *ch.wire;
                        if (wid >= nw) continue;
                        const uint32_t wlen = mod.wires[wid].width;
                        const uint32_t base = wire_bit_base[wid];
                        for (uint32_t k = 0; k < ch.width; ++k) {
                            const uint32_t off = ch.offset + k;
                            if (off < wlen) {
                                cell_out_csr[cur[base + off]++] = static_cast<uint32_t>(i);
                            }
                        }
                    }
                }
            }
        }

        // CSR index: bit -> (connection index, bit position within lhs; UINT32_MAX if widths differ).
        struct ConnBitRef {
            uint32_t conn_idx;
            uint32_t bit_pos;
        };
        std::vector<uint32_t> conn_lhs_off(total_bits + 1, 0);
        for (size_t i = 0; i < nconn; ++i) {
            for (const auto& ch : mod.connections[i].lhs.chunks()) {
                if (!ch.is_wire()) continue;
                const WireId wid = *ch.wire;
                if (wid >= nw) continue;
                const uint32_t wlen = mod.wires[wid].width;
                const uint32_t base = wire_bit_base[wid];
                for (uint32_t k = 0; k < ch.width; ++k) {
                    const uint32_t off = ch.offset + k;
                    if (off < wlen) ++conn_lhs_off[base + off + 1];
                }
            }
        }
        for (uint32_t b = 0; b < total_bits; ++b) {
            conn_lhs_off[b + 1] += conn_lhs_off[b];
        }
        std::vector<ConnBitRef> conn_lhs_csr(conn_lhs_off[total_bits]);
        {
            std::vector<uint32_t> cur = conn_lhs_off;
            for (size_t i = 0; i < nconn; ++i) {
                const auto& conn = mod.connections[i];
                const bool exact_width = (conn.lhs.width() == conn.rhs.width());
                uint32_t pos = 0;
                for (const auto& ch : conn.lhs.chunks()) {
                    if (ch.is_wire()) {
                        const WireId wid = *ch.wire;
                        const uint32_t wlen = (wid < nw) ? mod.wires[wid].width : 0;
                        const uint32_t base = (wid < nw) ? wire_bit_base[wid] : 0;
                        for (uint32_t k = 0; k < ch.width; ++k) {
                            const uint32_t off = ch.offset + k;
                            if (off < wlen) {
                                conn_lhs_csr[cur[base + off]++] = {
                                    static_cast<uint32_t>(i),
                                    exact_width ? (pos + k) : UINT32_MAX,
                                };
                            }
                        }
                    }
                    pos += ch.width;
                }
            }
        }

        std::vector<uint8_t> bit_live(total_bits, 0);
        std::vector<uint8_t> cell_live(nc, 0);
        std::vector<uint8_t> conn_all_rhs_live(nconn, 0);
        std::unordered_map<uint32_t, std::vector<SigBit>> multi_chunk_rhs_cache;
        std::vector<uint32_t> bq;
        bq.reserve(std::min<size_t>(total_bits, 65536));

        auto mark_bit_live = [&](uint32_t b) {
            if (b < total_bits && !bit_live[b]) {
                bit_live[b] = 1;
                bq.push_back(b);
            }
        };
        auto mark_sig_live = [&](const SigSpec& sig) {
            for (const auto& ch : sig.chunks()) {
                if (!ch.is_wire()) continue;
                const WireId wid = *ch.wire;
                if (wid >= nw) continue;
                const uint32_t wlen = mod.wires[wid].width;
                const uint32_t base = wire_bit_base[wid];
                for (uint32_t k = 0; k < ch.width; ++k) {
                    const uint32_t off = ch.offset + k;
                    if (off < wlen) mark_bit_live(base + off);
                }
            }
        };
        auto mark_cell_live = [&](size_t ci) {
            if (cell_live[ci]) return;
            cell_live[ci] = 1;
            const auto& c = mod.cells[ci];
            for (const auto& [pname, sig] : c.ports) {
                if (is_output_port_name(c, pname)) continue;
                mark_sig_live(sig);
            }
        };

        for (const auto& w : mod.wires) {
            if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut) {
                const uint32_t base = wire_bit_base[w.id];
                for (uint32_t k = 0; k < w.width; ++k) mark_bit_live(base + k);
            }
        }
        for (size_t i = 0; i < nc; ++i) {
            if (mod.cells[i].kind == CellKind::Instance) mark_cell_live(i);
        }

        for (size_t qhead = 0; qhead < bq.size(); ++qhead) {
            const uint32_t b = bq[qhead];
            for (uint32_t e = cell_out_off[b]; e < cell_out_off[b + 1]; ++e) {
                mark_cell_live(cell_out_csr[e]);
            }
            for (uint32_t e = conn_lhs_off[b]; e < conn_lhs_off[b + 1]; ++e) {
                const auto ref = conn_lhs_csr[e];
                const auto& rhs = mod.connections[ref.conn_idx].rhs;
                if (ref.bit_pos == UINT32_MAX) {
                    if (!conn_all_rhs_live[ref.conn_idx]) {
                        conn_all_rhs_live[ref.conn_idx] = 1;
                        mark_sig_live(rhs);
                    }
                    continue;
                }
                SigBit rb;
                if (rhs.chunks().size() == 1) {
                    const auto& ch = rhs.chunks()[0];
                    if (ch.is_wire()) {
                        rb = SigBit::from_wire(*ch.wire, ch.offset + ref.bit_pos);
                    } else {
                        rb = SigBit::from_const(ch.constant.bits[ref.bit_pos]);
                    }
                } else {
                    auto [it, ins] = multi_chunk_rhs_cache.emplace(ref.conn_idx, std::vector<SigBit>{});
                    if (ins) it->second = rhs.to_bits();
                    rb = it->second[ref.bit_pos];
                }
                if (rb.is_wire()) {
                    mark_bit_live(bit_id(*rb.wire, rb.offset));
                }
            }
        }

        std::vector<Cell> alive_cells;
        alive_cells.reserve(nc);
        for (size_t i = 0; i < nc; ++i) {
            if (cell_live[i]) {
                alive_cells.push_back(std::move(mod.cells[i]));
            } else {
                const auto k = mod.cells[i].kind;
                if (k == CellKind::GDff || k == CellKind::GAdff || k == CellKind::GSdff ||
                    k == CellKind::Dff  || k == CellKind::Adff  || k == CellKind::Sdff) {
                    ++stats.unloaded_dffs_removed;
                }
            }
        }
        const bool any_removed = (alive_cells.size() != mod.cells.size());
        mod.cells = std::move(alive_cells);
        if (any_removed) {
            mod.rebuild_indices();
            iter_changed = true;
        }

        // Remove dead connections and trim dead upper/inner bit lanes from partially-live
        // multi-bit connections so disconnected dead bits cannot keep upstream logic alive.
        std::vector<Connection> alive_conns;
        alive_conns.reserve(nconn);
        for (auto& conn : mod.connections) {
            if (conn.lhs == conn.rhs) {
                iter_changed = true;
                continue;
            }
            if (conn.lhs.width() != conn.rhs.width()) {
                bool any_lhs_live = false;
                for (const auto& ch : conn.lhs.chunks()) {
                    if (!ch.is_wire()) continue;
                    const WireId wid = *ch.wire;
                    if (wid >= nw) continue;
                    const uint32_t wlen = mod.wires[wid].width;
                    const uint32_t base = wire_bit_base[wid];
                    for (uint32_t k = 0; k < ch.width; ++k) {
                        if (ch.offset + k < wlen && bit_live[base + ch.offset + k]) {
                            any_lhs_live = true;
                            break;
                        }
                    }
                    if (any_lhs_live) break;
                }
                if (any_lhs_live) {
                    alive_conns.push_back(std::move(conn));
                } else {
                    iter_changed = true;
                }
                continue;
            }

            uint32_t live_cnt = 0;
            const uint32_t w = conn.lhs.width();
            for (const auto& ch : conn.lhs.chunks()) {
                if (!ch.is_wire()) continue;
                const WireId wid = *ch.wire;
                if (wid >= nw) continue;
                const uint32_t wlen = mod.wires[wid].width;
                const uint32_t base = wire_bit_base[wid];
                for (uint32_t k = 0; k < ch.width; ++k) {
                    if (ch.offset + k < wlen && bit_live[base + ch.offset + k]) ++live_cnt;
                }
            }
            if (live_cnt == 0) {
                iter_changed = true;
            } else if (live_cnt == w) {
                alive_conns.push_back(std::move(conn));
            } else {
                auto lbits = conn.lhs.to_bits();
                auto rbits = conn.rhs.to_bits();
                std::vector<SigBit> kept_l, kept_r;
                kept_l.reserve(live_cnt);
                kept_r.reserve(live_cnt);
                for (uint32_t p = 0; p < w; ++p) {
                    if (lbits[p].is_wire()) {
                        const uint32_t bid = bit_id(*lbits[p].wire, lbits[p].offset);
                        if (bid < total_bits && bit_live[bid]) {
                            kept_l.push_back(lbits[p]);
                            kept_r.push_back(rbits[p]);
                        }
                    }
                }
                alive_conns.push_back(Connection{SigSpec::from_bits(kept_l),
                                                 SigSpec::from_bits(kept_r)});
                iter_changed = true;
            }
        }
        mod.connections = std::move(alive_conns);

        // 4. 1-bit GF(2) XOR-Cone Tree Balancer (runs once after constant folding settles in
        //    post-bitblast `opt_clean_1bit`). ABC's `balance` only balances AND trees, leaving
        //    for-loop XOR chains (e.g. parallel CRC-32, BCH/ECC parity matrices) 64+ levels deep.
        //    Flattening pure GXor/GXnor/GNot DAGs with memoized GF(2) symmetric difference cancels
        //    all even-multiplicity duplicates (`x ^ x = 0`) and rebuilds minimum-depth balanced
        //    binary XOR trees with cross-output sub-expression sharing!
        if (!iter_changed && !ran_xor_balance && !cfg.word_level_share && !has_target_cells &&
            mod.processes.empty()) {
            ran_xor_balance = true;
            constexpr uint32_t kMinXorDepthToBalance = 6u;   // skip shallow <=5-deep XORs (e.g. CSA/FAs)
            constexpr uint32_t kXorDepthGainMargin   = 2u;   // require > log2(leaves)+2 depth saving
            constexpr size_t   kMaxXorConeLeaves     = 128u; // bounds per-node GF(2) vector work to O(N)

            auto bit_code = [](const SigBit& b) -> uint64_t {
                return (static_cast<uint64_t>(*b.wire) << 24) | static_cast<uint64_t>(b.offset);
            };
            auto code_to_bit = [](uint64_t code) -> SigBit {
                return SigBit::from_wire(static_cast<WireId>(code >> 24),
                                         static_cast<uint32_t>(code & 0xFFFFFFu));
            };

            std::unordered_map<uint64_t, size_t> xor_drv;
            xor_drv.reserve(mod.cells.size() / 4 + 16);
            std::vector<bool> is_xor_elig(mod.cells.size(), false);
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const Cell& c = mod.cells[ci];
                if (c.arith_src_id != 0) continue; // preserve tagged FA/HA & dissolved CSA cells
                if (c.kind != CellKind::GXor && c.kind != CellKind::GXnor && c.kind != CellKind::GNot) {
                    continue;
                }
                if (c.port("Y").width() != 1) continue;
                const SigBit yb = c.port("Y").bit(0);
                if (!yb.is_wire() || mod.wires[*yb.wire].formal_cut) continue;
                is_xor_elig[ci] = true;
                xor_drv[bit_code(yb)] = ci;
            }

            if (!xor_drv.empty()) {
                // Compute pure-XOR depth per eligible cell (GNot adds 0, GXor/GXnor adds 1).
                std::vector<int32_t> xdepth(mod.cells.size(), -1);
                uint32_t max_xd = 0;
                auto calc_xdepth = [&](size_t ci, auto& self) -> uint32_t {
                    if (xdepth[ci] >= 0) return static_cast<uint32_t>(xdepth[ci]);
                    xdepth[ci] = 0; // cycle guard
                    const Cell& c = mod.cells[ci];
                    uint32_t sub = 0;
                    auto check_in = [&](const SigBit& sb) {
                        if (!sb.is_wire()) return;
                        if (auto it = xor_drv.find(bit_code(sb)); it != xor_drv.end()) {
                            sub = std::max(sub, self(it->second, self));
                        }
                    };
                    check_in(c.port("A").bit(0));
                    if (c.kind != CellKind::GNot) check_in(c.port("B").bit(0));
                    const uint32_t d = (c.kind == CellKind::GNot) ? sub : (sub + 1u);
                    xdepth[ci] = static_cast<int32_t>(d);
                    return d;
                };
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (is_xor_elig[ci]) max_xd = std::max(max_xd, calc_xdepth(ci, calc_xdepth));
                }

                // Run GF(2) XOR-cone factoring & depth balancing whenever either:
                //   (a) deep unbalanced XOR chains exist (`max_xd >= 6`, e.g. CRC-32), OR
                //   (b) a multi-output linear parity network exists (`>= 4` roots with `>= 3` leaves
                //       and `>= 24` total leaf occurrences, e.g. CLMUL-32, BCH/ECC, AES MixColumns),
                //       enabling Paar's cross-output common-pair extraction (35-45% fewer XOR gates).
                constexpr size_t kMinPaarRoots       = 4u;
                constexpr size_t kMaxPaarRoots       = 512u;
                constexpr size_t kMinPaarLeafEntries = 24u;
                constexpr size_t kMaxPaarLeafEntries = 8192u;
                constexpr size_t kMaxPaarSteps       = 1024u;
                const bool try_xor_opt = (max_xd >= kMinXorDepthToBalance) ||
                                         (xor_drv.size() >= kMinPaarLeafEntries);
                if (try_xor_opt) {
                    // Memoized GF(2) canonical support per eligible cell.
                    struct XorSupport {
                        bool computed   = false;
                        bool overflowed = false;
                        bool parity     = false;
                        std::vector<uint64_t> leaves; // sorted unique bit_codes (odd multiplicity)
                    };
                    std::vector<XorSupport> sup(mod.cells.size());

                    auto get_sup = [&](size_t ci, auto& self) -> const XorSupport& {
                        auto& st = sup[ci];
                        if (st.computed) return st;
                        st.computed = true;
                        const Cell& c = mod.cells[ci];

                        auto eval_operand = [&](const SigBit& sb, std::vector<uint64_t>& out_v,
                                                bool& out_par) {
                            if (sb.is_const()) {
                                if (sb.constant == Bit::One) out_par = !out_par;
                                return;
                            }
                            const uint64_t bc = bit_code(sb);
                            if (auto it = xor_drv.find(bc); it != xor_drv.end()) {
                                const auto& cs = self(it->second, self);
                                if (!cs.overflowed) {
                                    out_v = cs.leaves;
                                    if (cs.parity) out_par = !out_par;
                                    return;
                                }
                            }
                            out_v.push_back(bc);
                        };

                        if (c.kind == CellKind::GNot) {
                            st.parity = true;
                            eval_operand(c.port("A").bit(0), st.leaves, st.parity);
                        } else {
                            std::vector<uint64_t> la, lb;
                            bool pa = false, pb = false;
                            eval_operand(c.port("A").bit(0), la, pa);
                            eval_operand(c.port("B").bit(0), lb, pb);
                            st.parity = pa ^ pb ^ (c.kind == CellKind::GXnor);
                            st.leaves.reserve(la.size() + lb.size());
                            std::set_symmetric_difference(la.begin(), la.end(),
                                                          lb.begin(), lb.end(),
                                                          std::back_inserter(st.leaves));
                            if (st.leaves.size() > kMaxXorConeLeaves) {
                                st.overflowed = true;
                                st.leaves.clear();
                                st.parity = false;
                            }
                        }
                        return st;
                    };

                    // Mark eligible cells whose output is consumed by a non-eligible cell, port,
                    // connection, or an overflowed eligible cell (these are XOR-cone roots).
                    std::vector<bool> is_xor_root(mod.cells.size(), false);
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        if (is_xor_elig[ci]) {
                            (void)get_sup(ci, get_sup);
                            const SigBit yb = mod.cells[ci].port("Y").bit(0);
                            if (mod.wires[*yb.wire].port_dir == PortDir::Output ||
                                mod.wires[*yb.wire].port_dir == PortDir::InOut) {
                                is_xor_root[ci] = true;
                            }
                        }
                    }
                    auto mark_consumer = [&](const SigSpec& s) {
                        for (const auto& sb : s.to_bits()) {
                            if (!sb.is_wire()) continue;
                            if (auto it = xor_drv.find(bit_code(sb)); it != xor_drv.end()) {
                                is_xor_root[it->second] = true;
                            }
                        }
                    };
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        const Cell& c = mod.cells[ci];
                        if (is_xor_elig[ci] && !sup[ci].overflowed) continue;
                        for (const auto& [pname, sig] : c.ports) {
                            if (!is_output_port_name(c, pname)) mark_consumer(sig);
                        }
                    }
                    for (const auto& conn : mod.connections) mark_consumer(conn.rhs);

                    // Collect candidate roots for depth balancing and/or Paar's cross-output CSE.
                    std::vector<size_t> deep_roots;
                    std::vector<size_t> paar_roots;
                    size_t paar_total_leaves = 0;
                    uint32_t max_paar_opt_d = 0;
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        if (!is_xor_root[ci] || !is_xor_elig[ci]) continue;
                        if (mod.cells[ci].kind == CellKind::GNot) continue;
                        const auto& st = sup[ci];
                        if (st.overflowed) continue;
                        const uint32_t cur_d = static_cast<uint32_t>(xdepth[ci]);
                        uint32_t opt_d = 0;
                        for (size_t n = st.leaves.size(); n > 1; n = (n + 1) / 2) ++opt_d;
                        if (cur_d >= kMinXorDepthToBalance && cur_d > opt_d + kXorDepthGainMargin) {
                            deep_roots.push_back(ci);
                        }
                        if (st.leaves.size() >= 3u) {
                            paar_roots.push_back(ci);
                            paar_total_leaves += st.leaves.size();
                            max_paar_opt_d = std::max(max_paar_opt_d, opt_d);
                        }
                    }

                    const bool use_paar =
                        (paar_roots.size() >= kMinPaarRoots && paar_roots.size() <= kMaxPaarRoots &&
                         paar_total_leaves >= kMinPaarLeafEntries &&
                         paar_total_leaves <= kMaxPaarLeafEntries);

                    if (!deep_roots.empty() || use_paar) {
                        // Shared pair memoization across all reconstructed XOR roots.
                        std::map<std::pair<uint64_t, uint64_t>, SigBit> xor_pair_cache;
                        std::vector<Cell> new_xor_cells;
                        auto make_xor2 = [&](SigBit a, SigBit b) -> SigBit {
                            uint64_t ca = bit_code(a), cb = bit_code(b);
                            if (ca > cb) { std::swap(ca, cb); std::swap(a, b); }
                            auto [it, ins] = xor_pair_cache.emplace(std::make_pair(ca, cb), SigBit{});
                            if (!ins) return it->second;
                            WireId nw = mod.add_temp_wire("xbal", 1);
                            Cell nc;
                            nc.name  = "_xbal_" + std::to_string(mod.cells.size() + new_xor_cells.size()) + "_";
                            nc.kind  = CellKind::GXor;
                            nc.ports = {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod.wire_sig(nw)}};
                            new_xor_cells.push_back(std::move(nc));
                            SigBit yb = SigBit::from_wire(nw, 0);
                            it->second = yb;
                            return yb;
                        };
                        auto make_not1 = [&](SigBit a) -> SigBit {
                            WireId nw = mod.add_temp_wire("xbaln", 1);
                            Cell nc;
                            nc.name  = "_xbaln_" + std::to_string(mod.cells.size() + new_xor_cells.size()) + "_";
                            nc.kind  = CellKind::GNot;
                            nc.ports = {{"A", SigSpec(a)}, {"Y", mod.wire_sig(nw)}};
                            new_xor_cells.push_back(std::move(nc));
                            return SigBit::from_wire(nw, 0);
                        };

                        // Build unified target root list (deduplicated).
                        std::vector<bool> in_targets(mod.cells.size(), false);
                        std::vector<size_t> target_roots;
                        if (use_paar) {
                            for (size_t ci : paar_roots) {
                                if (!in_targets[ci]) { in_targets[ci] = true; target_roots.push_back(ci); }
                            }
                        }
                        for (size_t ci : deep_roots) {
                            if (!in_targets[ci]) { in_targets[ci] = true; target_roots.push_back(ci); }
                        }

                        // Count original GXor/GXnor cells strictly inside the target cones.
                        std::vector<bool> in_target_cone(mod.cells.size(), false);
                        std::vector<size_t> dfs_stk = target_roots;
                        for (size_t ci : target_roots) in_target_cone[ci] = true;
                        while (!dfs_stk.empty()) {
                            size_t u = dfs_stk.back();
                            dfs_stk.pop_back();
                            const Cell& uc = mod.cells[u];
                            auto push_in = [&](const SigBit& sb) {
                                if (!sb.is_wire()) return;
                                if (auto it = xor_drv.find(bit_code(sb)); it != xor_drv.end()) {
                                    size_t v = it->second;
                                    if (!in_target_cone[v] && !sup[v].overflowed) {
                                        in_target_cone[v] = true;
                                        dfs_stk.push_back(v);
                                    }
                                }
                            };
                            push_in(uc.port("A").bit(0));
                            if (uc.kind != CellKind::GNot) push_in(uc.port("B").bit(0));
                        }
                        size_t orig_target_xors = 0;
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (in_target_cone[ci] && mod.cells[ci].kind != CellKind::GNot) {
                                ++orig_target_xors;
                            }
                        }

                        std::vector<bool> replaced_root(mod.cells.size(), false);
                        std::vector<std::pair<size_t, SigBit>> pending_repls;

                        if (use_paar && !target_roots.empty()) {
                            // Depth-bounded Paar's algorithm (1997): greedily extract the highest-
                            // frequency pair (u, v) shared across >= 2 output parity cones while
                            // bounding resulting node depth to `<= max_paar_opt_d + 2` so delay
                            // stays logarithmic while XOR gate count drops 35-45%.
                            constexpr uint32_t kPaarDepthSlack = 2u;
                            const uint32_t max_paar_depth = max_paar_opt_d + kPaarDepthSlack;

                            std::unordered_map<uint64_t, uint32_t> code_to_vid;
                            std::vector<SigBit> var_bit;
                            std::vector<uint32_t> var_depth;
                            auto intern_leaf = [&](uint64_t code) -> uint32_t {
                                auto [it, ins] = code_to_vid.emplace(code, static_cast<uint32_t>(var_bit.size()));
                                if (ins) {
                                    var_bit.push_back(code_to_bit(code));
                                    var_depth.push_back(0u);
                                }
                                return it->second;
                            };

                            std::vector<std::vector<uint32_t>> cones(target_roots.size());
                            for (size_t ri = 0; ri < target_roots.size(); ++ri) {
                                const auto& st = sup[target_roots[ri]];
                                auto& cvec = cones[ri];
                                cvec.reserve(st.leaves.size());
                                for (uint64_t code : st.leaves) cvec.push_back(intern_leaf(code));
                                std::sort(cvec.begin(), cvec.end());
                            }

                            for (size_t step = 0; step < kMaxPaarSteps; ++step) {
                                std::unordered_map<uint64_t, uint32_t> pair_freq;
                                pair_freq.reserve(1024);
                                uint64_t best_key = 0;
                                uint32_t best_cnt = 1;
                                uint32_t best_d   = UINT32_MAX;

                                for (const auto& cvec : cones) {
                                    const size_t n = cvec.size();
                                    if (n < 2) continue;
                                    for (size_t i = 0; i < n; ++i) {
                                        const uint32_t u = cvec[i];
                                        const uint32_t du = var_depth[u];
                                        if (du + 1u >= max_paar_depth) continue;
                                        for (size_t j = i + 1; j < n; ++j) {
                                            const uint32_t v = cvec[j];
                                            const uint32_t nd = std::max(du, var_depth[v]) + 1u;
                                            if (nd > max_paar_depth) continue;
                                            const uint64_t pk = (static_cast<uint64_t>(u) << 32) | v;
                                            const uint32_t cnt = ++pair_freq[pk];
                                            if (cnt > best_cnt || (cnt == best_cnt && nd < best_d)) {
                                                best_cnt = cnt;
                                                best_d   = nd;
                                                best_key = pk;
                                            }
                                        }
                                    }
                                }
                                if (best_cnt < 2u) break;

                                const uint32_t u = static_cast<uint32_t>(best_key >> 32);
                                const uint32_t v = static_cast<uint32_t>(best_key & 0xFFFFFFFFu);
                                const uint32_t new_vid = static_cast<uint32_t>(var_bit.size());
                                var_bit.push_back(make_xor2(var_bit[u], var_bit[v]));
                                var_depth.push_back(best_d);

                                for (auto& cvec : cones) {
                                    auto it_u = std::lower_bound(cvec.begin(), cvec.end(), u);
                                    if (it_u == cvec.end() || *it_u != u) continue;
                                    auto it_v = std::lower_bound(it_u + 1, cvec.end(), v);
                                    if (it_v == cvec.end() || *it_v != v) continue;
                                    cvec.erase(it_v);
                                    cvec.erase(it_u);
                                    cvec.push_back(new_vid); // strictly largest ID -> stays sorted!
                                }
                            }

                            // Finish each remaining cone with a minimum-depth balanced tree
                            // (pairing lowest-depth terms first via Huffman-like heap).
                            for (size_t ri = 0; ri < target_roots.size(); ++ri) {
                                const size_t ci = target_roots[ri];
                                const auto& st = sup[ci];
                                const auto& cvec = cones[ri];
                                SigBit res_b;
                                if (cvec.empty()) {
                                    res_b = SigBit::from_const(st.parity ? Bit::One : Bit::Zero);
                                } else {
                                    using DItem = std::pair<uint32_t, SigBit>;
                                    std::vector<DItem> items;
                                    items.reserve(cvec.size());
                                    for (uint32_t vid : cvec) items.emplace_back(var_depth[vid], var_bit[vid]);
                                    while (items.size() > 1) {
                                        std::sort(items.begin(), items.end(),
                                                  [](const DItem& x, const DItem& y) { return x.first < y.first; });
                                        std::vector<DItem> next;
                                        next.reserve((items.size() + 1) / 2);
                                        for (size_t k = 0; k < items.size(); k += 2) {
                                            if (k + 1 < items.size()) {
                                                SigBit nb = make_xor2(items[k].second, items[k + 1].second);
                                                uint32_t nd = std::max(items[k].first, items[k + 1].first) + 1u;
                                                next.emplace_back(nd, nb);
                                            } else {
                                                next.push_back(items[k]);
                                            }
                                        }
                                        items = std::move(next);
                                    }
                                    res_b = st.parity ? make_not1(items[0].second) : items[0].second;
                                }
                                replaced_root[ci] = true;
                                pending_repls.emplace_back(ci, res_b);
                            }
                        } else {
                            for (size_t ci : deep_roots) {
                                const auto& st = sup[ci];
                                SigBit res_b;
                                if (st.leaves.empty()) {
                                    res_b = SigBit::from_const(st.parity ? Bit::One : Bit::Zero);
                                } else {
                                    std::vector<SigBit> level;
                                    level.reserve(st.leaves.size());
                                    for (uint64_t code : st.leaves) level.push_back(code_to_bit(code));
                                    while (level.size() > 1) {
                                        std::vector<SigBit> next;
                                        next.reserve((level.size() + 1) / 2);
                                        for (size_t k = 0; k < level.size(); k += 2) {
                                            if (k + 1 < level.size()) {
                                                next.push_back(make_xor2(level[k], level[k + 1]));
                                            } else {
                                                next.push_back(level[k]);
                                            }
                                        }
                                        level = std::move(next);
                                    }
                                    res_b = st.parity ? make_not1(level[0]) : level[0];
                                }
                                replaced_root[ci] = true;
                                pending_repls.emplace_back(ci, res_b);
                            }
                        }

                        // Count newly created GXor cells (excluding GNot parity inverters).
                        size_t new_xor_only = 0;
                        for (const auto& nc : new_xor_cells) {
                            if (nc.kind == CellKind::GXor) ++new_xor_only;
                        }

                        // Commit policy:
                        //  - When deep unbalanced XOR chains were flattened (`!deep_roots.empty()`),
                        //    allow up to 1.35x of original XOR count (guards against multi-fanout
                        //    GF(2^8) multiplier explosion while letting CRC-32/BCH balance).
                        //  - When only shallow multi-output Paar CSE ran (`deep_roots.empty()`),
                        //    require a strict XOR gate count reduction (`new_xor_only < orig_target_xors`).
                        constexpr double kMaxXorBalanceAreaRatio = 1.35;
                        const size_t max_allowed_xor_cells =
                            !deep_roots.empty()
                                ? (static_cast<size_t>(static_cast<double>(orig_target_xors) *
                                                       kMaxXorBalanceAreaRatio) + 16u)
                                : (orig_target_xors > 4u ? orig_target_xors - 4u : 0u);
                        if (!pending_repls.empty() && new_xor_only <= max_allowed_xor_cells) {
                            for (const auto& [ci, res_b] : pending_repls) {
                                mod.connect(mod.cells[ci].port("Y"), SigSpec(res_b));
                            }
                            std::vector<Cell> kept_x;
                            kept_x.reserve(mod.cells.size() + new_xor_cells.size());
                            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                                if (!replaced_root[ci]) kept_x.push_back(std::move(mod.cells[ci]));
                            }
                            for (auto& nc : new_xor_cells) {
                                nc.id = static_cast<CellId>(kept_x.size());
                                kept_x.push_back(std::move(nc));
                            }
                            mod.cells = std::move(kept_x);
                            mod.rebuild_indices();
                            iter_changed = true;
                        }
                    }
                }
            }
        }

        if (!iter_changed) break;
        changed = true;
    }

    if (mod.prune_unused_wires() > 0) changed = true;
    return changed;
}

} // namespace

PassResult OptCleanPass::run(ir::Design& design) {
    PassResult res;
    last_stats_ = {};
    for (auto& mod : design.modules) {
        if (clean_module(mod, cfg_, guidance_, last_stats_)) res.changed = true;
    }
    return res;
}

} // namespace neo::passes
