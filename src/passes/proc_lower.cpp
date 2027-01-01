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

#include "neo/passes/proc_lower.hpp"

#include <map>
#include <set>

namespace neo::passes {

namespace {

using namespace neo::ir;

/// Tracks the current symbolic SigSpec value for each target wire during
/// lowering of a process decision tree.
using StateMap = std::map<WireId, SigSpec>;

void collect_targets(const std::vector<ProcStmt>& stmts,
                     std::set<WireId>& out,
                     std::map<WireId, std::vector<bool>>& assigned_bits,
                     const Module& mod) {
    for (const auto& stmt : stmts) {
        if (const auto* assign = std::get_if<ProcAssign>(&stmt)) {
            for (const auto& c : assign->lhs.chunks()) {
                if (c.is_wire()) {
                    const WireId wid = *c.wire;
                    out.insert(wid);
                    auto& mask = assigned_bits[wid];
                    if (mask.empty()) mask.assign(mod.wires[wid].width, false);
                    for (uint32_t i = 0; i < c.width && c.offset + i < mask.size(); ++i) {
                        mask[c.offset + i] = true;
                    }
                }
            }
        } else if (const auto* sw = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            for (const auto& kase : (*sw)->cases) {
                collect_targets(kase.body, out, assigned_bits, mod);
            }
        }
    }
}

/// Apply `lhs = rhs` onto `state`, supporting both full-wire and partial-slice targets.
void apply_assign(const Module& mod, StateMap& state, const ProcAssign& assign) {
    std::vector<SigBit> rhs_bits = assign.rhs.to_bits();
    uint32_t rhs_pos = 0;

    for (const auto& c : assign.lhs.chunks()) {
        if (!c.is_wire()) {
            rhs_pos += c.width;
            continue;
        }
        const WireId wid = *c.wire;
        auto it = state.find(wid);
        if (it == state.end()) {
            it = state.emplace(wid, mod.wire_sig(wid)).first;
        }
        std::vector<SigBit> cur_bits = it->second.to_bits();
        for (uint32_t i = 0; i < c.width; ++i) {
            cur_bits[c.offset + i] = rhs_bits[rhs_pos++];
        }
        it->second = SigSpec::from_bits(cur_bits);
    }
}

SigSpec emit_eq(Module& mod, const SigSpec& a, const SigSpec& b) {
    WireId y = mod.add_temp_wire("cmp", 1);
    mod.add_anon_cell("eq", CellKind::Eq, {
        {"A", a},
        {"B", b},
        {"Y", mod.wire_sig(y)},
    });
    return mod.wire_sig(y);
}

SigSpec emit_or(Module& mod, const SigSpec& a, const SigSpec& b) {
    WireId y = mod.add_temp_wire("or", a.width());
    mod.add_anon_cell("or", CellKind::Or, {
        {"A", a},
        {"B", b},
        {"Y", mod.wire_sig(y)},
    });
    return mod.wire_sig(y);
}

SigSpec emit_mux(Module& mod, const SigSpec& sel, const SigSpec& d0, const SigSpec& d1) {
    if (d0 == d1) return d0;
    if (sel.is_const()) {
        const Bit b = sel.as_const().bits[0];
        if (b == Bit::Zero) return d0;
        if (b == Bit::One) return d1;
    }
    const uint32_t w = d0.width();
    if (w == 1) {
        WireId y = mod.add_temp_wire("mux", 1);
        mod.add_anon_cell("mux", CellKind::Mux, {
            {"A", d0},
            {"B", d1},
            {"S", sel},
            {"Y", mod.wire_sig(y)},
        });
        return mod.wire_sig(y);
    }

    // Slice-exact muxing: only emit Mux cells for bit ranges where d0 and d1 actually differ!
    // Prevents an `always_ff` updating 1 element of a large array (e.g. 64 of 2048 bits)
    // from creating redundant 2048-bit muxes on untouched slices.
    auto b0 = d0.to_bits();
    auto b1 = d1.to_bits();
    std::vector<SigBit> out_bits(w);
    uint32_t i = 0;
    while (i < w) {
        if (b0[i] == b1[i]) {
            out_bits[i] = b0[i];
            ++i;
            continue;
        }
        uint32_t j = i;
        while (j < w && b0[j] != b1[j]) ++j;
        const uint32_t sw = j - i;
        std::vector<SigBit> s0(b0.begin() + i, b0.begin() + j);
        std::vector<SigBit> s1(b1.begin() + i, b1.begin() + j);
        WireId y = mod.add_temp_wire("mux", sw);
        mod.add_anon_cell("mux", CellKind::Mux, {
            {"A", SigSpec::from_bits(s0)},
            {"B", SigSpec::from_bits(s1)},
            {"S", sel},
            {"Y", mod.wire_sig(y)},
        });
        for (uint32_t k = 0; k < sw; ++k) {
            out_bits[i + k] = SigBit::from_wire(y, k);
        }
        i = j;
    }
    return SigSpec::from_bits(out_bits);
}

SigSpec build_case_match(Module& mod, const SigSpec& cond, const std::vector<SigSpec>& compares) {
    SigSpec match;
    for (const auto& cmp : compares) {
        SigSpec term;
        if (cmp.is_const()) {
            const auto& bits = cmp.as_const().bits;
            bool has_wildcard = false;
            for (Bit b : bits) {
                if (b == Bit::X || b == Bit::Z) { has_wildcard = true; break; }
            }
            if (has_wildcard) {
                // casez / casex wildcard mask: compare only non-X/Z care bits.
                std::vector<SigBit> c_bits, p_bits;
                const uint32_t w = std::min(cond.width(), cmp.width());
                for (uint32_t i = 0; i < w; ++i) {
                    if (bits[i] == Bit::Zero || bits[i] == Bit::One) {
                        c_bits.push_back(cond.bit(i));
                        p_bits.push_back(SigBit::from_const(bits[i]));
                    }
                }
                if (c_bits.empty()) {
                    term = SigSpec::constant(1, 1);
                } else {
                    term = emit_eq(mod, SigSpec::from_bits(c_bits), SigSpec::from_bits(p_bits));
                }
            } else if (cond.width() == 1 && bits[0] == Bit::One) {
                term = cond;
            } else {
                term = emit_eq(mod, cond, cmp);
            }
        } else {
            term = emit_eq(mod, cond, cmp);
        }
        match = match.empty() ? term : emit_or(mod, match, term);
    }
    return match;
}

void lower_stmts(Module& mod, const std::vector<ProcStmt>& stmts, StateMap& state) {
    for (const auto& stmt : stmts) {
        if (const auto* assign = std::get_if<ProcAssign>(&stmt)) {
            apply_assign(mod, state, *assign);
            continue;
        }
        if (const auto* sw_ptr = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            const ProcSwitch& sw = **sw_ptr;
            // Evaluate each case branch independently from the pre-switch state.
            const StateMap base_state = state;

            std::vector<StateMap> case_states;
            case_states.reserve(sw.cases.size());
            int default_idx = -1;

            for (size_t i = 0; i < sw.cases.size(); ++i) {
                if (sw.cases[i].is_default()) default_idx = static_cast<int>(i);
                StateMap branch = base_state;
                lower_stmts(mod, sw.cases[i].body, branch);
                case_states.push_back(std::move(branch));
            }

            // Start from default branch (if present) or fall-through base state.
            StateMap merged = (default_idx >= 0) ? case_states[default_idx] : base_state;

            // Detect pairwise mutually-exclusive constant cases (e.g., decoded dynamic array writes
            // `arr[idx] <= rhs` or `case (sel) 0: ... 1: ... 63: ...`).
            // For mutually-exclusive cases, any bit unchanged from the default state in case i
            // does NOT need to be muxed by case i — turning O(N^2) mux chains (depth 64) into
            // O(N) single-level muxes (depth 1) and unlocking EDFQ enable-DFF inference!
            bool mutually_exclusive = (sw.cases.size() >= 2);
            std::set<std::vector<Bit>> seen_const_keys;
            for (size_t i = 0; i < sw.cases.size() && mutually_exclusive; ++i) {
                if (static_cast<int>(i) == default_idx) continue;
                if (sw.cases[i].compare.empty()) { mutually_exclusive = false; break; }
                for (const auto& cmp : sw.cases[i].compare) {
                    if (!cmp.is_const() || !cmp.as_const().is_fully_defined()) {
                        mutually_exclusive = false;
                        break;
                    }
                    auto key = cmp.as_const().bits;
                    if (!seen_const_keys.insert(std::move(key)).second) {
                        mutually_exclusive = false;
                        break;
                    }
                }
            }

            if (mutually_exclusive) {
                const StateMap& def_state =
                    (default_idx >= 0) ? case_states[default_idx] : base_state;

                // Trim leading constant-0 MSBs from `sw.cond` (IEEE 1800 context-determined sizing
                // widens `case (sig_10b) 0: ... 256: ...` to 32 bits because integer literals are
                // 32-bit). Using the effective non-zero width unlocks Shannon, sparse-trie, and
                // Even/Odd dual-LUT sharing on all Verilog cases with unsized integer labels!
                auto raw_cond_bits = sw.cond.to_bits();
                uint32_t cond_w = static_cast<uint32_t>(raw_cond_bits.size());
                while (cond_w > 1 && raw_cond_bits[cond_w - 1].is_const() &&
                       raw_cond_bits[cond_w - 1].constant == Bit::Zero) {
                    --cond_w;
                }
                const SigSpec eff_cond =
                    (cond_w < sw.cond.width()) ? sw.cond.slice(0, cond_w) : sw.cond;

                // Helper: try to build a direct value -> case_index table for dense constant-key
                // switches (e.g. 256-entry AES S-boxes, 32:1 regfile muxes, lookup tables) so we
                // can lower them as O(log2 N) binary Shannon mux trees with ZERO Eq comparators!
                bool shannon_ok = (cond_w >= 2 && cond_w <= 10);
                std::vector<int> val_to_case;
                size_t covered_vals = 0;
                if (shannon_ok) {
                    const size_t table_sz = size_t{1} << cond_w;
                    val_to_case.assign(table_sz, -1);
                    for (size_t i = 0; i < sw.cases.size() && shannon_ok; ++i) {
                        if (static_cast<int>(i) == default_idx) continue;
                        for (const auto& cmp : sw.cases[i].compare) {
                            const auto& cbits = cmp.as_const().bits;
                            uint32_t key_val = 0;
                            for (size_t k = 0; k < cbits.size(); ++k) {
                                if (cbits[k] == Bit::One) {
                                    if (k >= cond_w) { shannon_ok = false; break; }
                                    key_val |= (1u << k);
                                }
                            }
                            if (!shannon_ok) break;
                            val_to_case[key_val] = static_cast<int>(i);
                            ++covered_vals;
                        }
                    }
                    // Use Shannon tree when small (<= 64 entries) or reasonably dense (>= 25% full).
                    if (shannon_ok && cond_w > 6 && covered_vals * 4 < table_sz) {
                        shannon_ok = false;
                    }
                }

                // Memoized 1-bit gate builders (shared across all bits of this switch!).
                auto sigbit_key = [](const SigBit& sb) -> uint64_t {
                    if (sb.is_const()) return static_cast<uint64_t>(sb.constant);
                    return (1ULL << 62) | (static_cast<uint64_t>(*sb.wire) << 24) | sb.offset;
                };
                std::unordered_map<uint64_t, SigBit> not_memo;
                std::unordered_map<uint64_t, SigBit> bin_memo;
                struct MuxKey {
                    uint64_t a, b, s;
                    bool operator==(const MuxKey&) const = default;
                };
                struct MuxKeyHash {
                    size_t operator()(const MuxKey& k) const {
                        return static_cast<size_t>(k.a ^ (k.b * 2654435761ULL) ^ (k.s * 2246822519ULL));
                    }
                };
                std::unordered_map<MuxKey, SigBit, MuxKeyHash> mux_memo;

                auto bit_not = [&](const SigBit& a) -> SigBit {
                    if (a.is_const()) {
                        if (a.constant == Bit::Zero) return SigBit::from_const(Bit::One);
                        if (a.constant == Bit::One) return SigBit::from_const(Bit::Zero);
                    }
                    uint64_t k = sigbit_key(a);
                    if (auto it = not_memo.find(k); it != not_memo.end()) return it->second;
                    WireId y = mod.add_temp_wire("sn", 1);
                    mod.add_anon_cell("sn", CellKind::GNot,
                                      {{"A", SigSpec(a)}, {"Y", mod.wire_sig(y)}});
                    SigBit res = SigBit::from_wire(y, 0);
                    not_memo.emplace(k, res);
                    return res;
                };
                auto bit_bin = [&](CellKind kind, SigBit a, SigBit b) -> SigBit {
                    uint64_t ka = sigbit_key(a), kb = sigbit_key(b);
                    if (ka > kb) { std::swap(a, b); std::swap(ka, kb); }
                    uint64_t key = (static_cast<uint64_t>(kind) << 56) ^ ka ^ (kb * 11400714819323198485ULL);
                    if (auto it = bin_memo.find(key); it != bin_memo.end()) return it->second;
                    WireId y = mod.add_temp_wire("sb", 1);
                    mod.add_anon_cell("sb", kind,
                                      {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod.wire_sig(y)}});
                    SigBit res = SigBit::from_wire(y, 0);
                    bin_memo.emplace(key, res);
                    return res;
                };
                auto bit_and = [&](const SigBit& a, const SigBit& b) -> SigBit {
                    if (a.is_const() && a.constant == Bit::Zero) return a;
                    if (b.is_const() && b.constant == Bit::Zero) return b;
                    if (a.is_const() && a.constant == Bit::One) return b;
                    if (b.is_const() && b.constant == Bit::One) return a;
                    if (a == b) return a;
                    return bit_bin(CellKind::GAnd, a, b);
                };
                auto bit_or = [&](const SigBit& a, const SigBit& b) -> SigBit {
                    if (a.is_const() && a.constant == Bit::One) return a;
                    if (b.is_const() && b.constant == Bit::One) return b;
                    if (a.is_const() && a.constant == Bit::Zero) return b;
                    if (b.is_const() && b.constant == Bit::Zero) return a;
                    if (a == b) return a;
                    return bit_bin(CellKind::GOr, a, b);
                };
                auto bit_mux = [&](const SigBit& d0, const SigBit& d1, const SigBit& s) -> SigBit {
                    if (d0 == d1) return d0;
                    if (s.is_const() && s.constant == Bit::Zero) return d0;
                    if (s.is_const() && s.constant == Bit::One) return d1;
                    if (d0.is_const() && d0.constant == Bit::Zero) {
                        if (d1.is_const() && d1.constant == Bit::One) return s;
                        return bit_and(s, d1);
                    }
                    if (d1.is_const() && d1.constant == Bit::Zero) {
                        if (d0.is_const() && d0.constant == Bit::One) return bit_not(s);
                        return bit_and(bit_not(s), d0);
                    }
                    if (d0.is_const() && d0.constant == Bit::One) {
                        return bit_or(bit_not(s), d1);
                    }
                    if (d1.is_const() && d1.constant == Bit::One) {
                        return bit_or(s, d0);
                    }
                    MuxKey mk{sigbit_key(d0), sigbit_key(d1), sigbit_key(s)};
                    if (auto it = mux_memo.find(mk); it != mux_memo.end()) return it->second;
                    WireId y = mod.add_temp_wire("sm", 1);
                    mod.add_anon_cell("sm", CellKind::GMux,
                                      {{"A", SigSpec(d0)}, {"B", SigSpec(d1)},
                                       {"S", SigSpec(s)}, {"Y", mod.wire_sig(y)}});
                    SigBit res = SigBit::from_wire(y, 0);
                    mux_memo.emplace(mk, res);
                    return res;
                };
                auto balanced_or = [&](std::vector<SigBit> terms) -> SigBit {
                    if (terms.empty()) return SigBit::from_const(Bit::Zero);
                    while (terms.size() > 1) {
                        std::vector<SigBit> next;
                        next.reserve((terms.size() + 1) / 2);
                        for (size_t i = 0; i < terms.size(); i += 2) {
                            if (i + 1 < terms.size()) next.push_back(bit_or(terms[i], terms[i + 1]));
                            else next.push_back(terms[i]);
                        }
                        terms = std::move(next);
                    }
                    return terms[0];
                };

                // Shared sparse binary trie decoder (`cond[cond_w-1:lo_bit] == (val >> lo_bit)`):
                // shares upper-bit prefix ANDs across all keys in multi-way constant switches
                // (replaces N separate cond_w-bit Eq comparators with ~N shared AND2 gates!).
                std::unordered_map<uint64_t, SigBit> trie_memo;
                auto trie_match = [&](uint32_t val, uint32_t lo_bit, auto& self) -> SigBit {
                    if (lo_bit >= cond_w) return SigBit::from_const(Bit::One);
                    const uint64_t tk = (static_cast<uint64_t>(lo_bit) << 32) |
                                        static_cast<uint64_t>(val >> lo_bit);
                    if (auto it = trie_memo.find(tk); it != trie_memo.end()) return it->second;
                    SigBit parent = self(val, lo_bit + 1, self);
                    SigBit cbit   = eff_cond.bit(lo_bit);
                    SigBit lit    = ((val >> lo_bit) & 1u) ? cbit : bit_not(cbit);
                    SigBit res    = bit_and(parent, lit);
                    trie_memo.emplace(tk, res);
                    return res;
                };

                // Helper: parse a constant compare key into uint32_t when it fits within `cond_w <= 16`.
                auto const_cmp_u32 = [&](const SigSpec& cmp, uint32_t& out_val) -> bool {
                    if (cond_w == 0 || cond_w > 16 || !cmp.is_const()) return false;
                    const auto& cb = cmp.as_const().bits;
                    uint32_t v = 0;
                    for (uint32_t k = 0; k < cb.size(); ++k) {
                        if (cb[k] == Bit::One) {
                            if (k >= cond_w) return false;
                            v |= (1u << k);
                        } else if (cb[k] != Bit::Zero) {
                            return false;
                        }
                    }
                    out_val = v;
                    return true;
                };

                // Lazily emit match select signal `cond == key_i` only for cases that actually need it.
                // Uses the shared sparse binary trie decoder on multi-way switches (>= 6 cases,
                // cond_w <= 16) so 65..257-entry LUT switches share all upper prefix decode gates.
                constexpr size_t kMinTrieDecodeCases = 6;
                const bool use_trie_decode =
                    (cond_w >= 2 && cond_w <= 16 && sw.cases.size() >= kMinTrieDecodeCases);
                std::vector<SigSpec> case_sels(sw.cases.size());
                auto get_case_sel = [&](size_t i) -> const SigSpec& {
                    if (case_sels[i].empty()) {
                        if (use_trie_decode) {
                            std::vector<SigBit> terms;
                            bool all_ok = !sw.cases[i].compare.empty();
                            for (const auto& cmp : sw.cases[i].compare) {
                                uint32_t v = 0;
                                if (!const_cmp_u32(cmp, v)) { all_ok = false; break; }
                                terms.push_back(trie_match(v, 0, trie_match));
                            }
                            if (all_ok) {
                                case_sels[i] = SigSpec(balanced_or(std::move(terms)));
                                return case_sels[i];
                            }
                        }
                        case_sels[i] = build_case_match(mod, sw.cond, sw.cases[i].compare);
                    }
                    return case_sels[i];
                };

                // Collect union of all target wires touched by any branch.
                std::set<WireId> all_keys;
                for (const auto& [k, _] : def_state) all_keys.insert(k);
                for (size_t i = 0; i < sw.cases.size(); ++i) {
                    for (const auto& [k, _] : case_states[i]) all_keys.insert(k);
                }

                // Dual-Consecutive Even/Odd Table Bank Sharing:
                // Detects pairs of equal-width targets (w0, w1) in a mutually-exclusive switch
                // with consecutive integer keys 0..M-1 (M >= 16, M even) where w0 = table[k] and
                // w1 = table[k+1] (plus optional clamped endpoint k == M: w0 = w1 = table[M]).
                // Replaces two full N:1 muxes (2N terms/bit) with one shared Even bank (M/2+1 terms)
                // + one shared Odd bank (M/2 terms) + 1 output swap mux (~48% smaller!).
                std::set<WireId> paired_done;
                constexpr uint32_t kMinEvenOddEntries = 16;
                constexpr uint32_t kMinEvenOddWidth   = 8;
                if (cond_w >= 4 && cond_w <= 16 && sw.cases.size() >= kMinEvenOddEntries) {
                    std::unordered_map<uint32_t, size_t> key_to_case;
                    bool has_non_int_case = false;
                    for (size_t i = 0; i < sw.cases.size(); ++i) {
                        if (static_cast<int>(i) == default_idx) continue;
                        if (sw.cases[i].compare.size() != 1) { has_non_int_case = true; continue; }
                        uint32_t v = 0;
                        if (const_cmp_u32(sw.cases[i].compare[0], v)) {
                            key_to_case[v] = i;
                        } else {
                            has_non_int_case = true;
                        }
                    }
                    // Count maximal contiguous integer prefix 0..K-1.
                    uint32_t K = 0;
                    while (key_to_case.contains(K)) ++K;
                    // Allow M = K (even) or M = K - 1 (even, with clamped endpoint at index M).
                    const bool try_clamped = (K >= kMinEvenOddEntries + 1 && (K % 2 == 1));
                    const uint32_t M = try_clamped ? (K - 1) : (K & ~1u);
                    if (!has_non_int_case && M >= kMinEvenOddEntries && key_to_case.size() == K) {
                        std::vector<WireId> cands;
                        for (WireId wid : all_keys) {
                            const SigSpec def_s =
                                def_state.contains(wid) ? def_state.at(wid) : mod.wire_sig(wid);
                            if (def_s.width() < kMinEvenOddWidth) continue;
                            bool all_present = true;
                            for (uint32_t k = 0; k < K; ++k) {
                                if (!case_states[key_to_case[k]].contains(wid)) {
                                    all_present = false;
                                    break;
                                }
                            }
                            if (all_present) cands.push_back(wid);
                        }

                        for (size_t a = 0; a < cands.size(); ++a) {
                            WireId w0 = cands[a];
                            if (paired_done.contains(w0)) continue;
                            const uint32_t ww = mod.wires[w0].width;
                            for (size_t b = 0; b < cands.size(); ++b) {
                                if (a == b) continue;
                                WireId w1 = cands[b];
                                if (paired_done.contains(w1) || mod.wires[w1].width != ww) continue;

                                // Verify shift-by-1 property: w1[k] == w0[k+1] for k = 0..M-2.
                                bool match_shift = true;
                                for (uint32_t k = 0; k + 1 < M; ++k) {
                                    if (case_states[key_to_case[k]].at(w1) !=
                                        case_states[key_to_case[k + 1]].at(w0)) {
                                        match_shift = false;
                                        break;
                                    }
                                }
                                if (!match_shift) continue;
                                const SigSpec last_t = case_states[key_to_case[M - 1]].at(w1);
                                if (try_clamped) {
                                    // Clamped case M must satisfy w0[M] == w1[M] == table[M].
                                    if (case_states[key_to_case[M]].at(w0) != last_t ||
                                        case_states[key_to_case[M]].at(w1) != last_t) {
                                        continue;
                                    }
                                }

                                // Build table[0..M] bit vectors.
                                std::vector<std::vector<SigBit>> tbl(M + 1);
                                for (uint32_t k = 0; k < M; ++k) {
                                    tbl[k] = case_states[key_to_case[k]].at(w0).to_bits();
                                }
                                tbl[M] = last_t.to_bits();

                                // Shared sparse-trie 1-hot dec[0..K-1], even_sel[0..M/2], odd_sel[0..M/2-1].
                                std::vector<SigBit> dec(K);
                                for (uint32_t k = 0; k < K; ++k) {
                                    dec[k] = trie_match(k, 0, trie_match);
                                }
                                const uint32_t half = M / 2;
                                std::vector<SigBit> even_sel(half + 1);
                                even_sel[0] = dec[0];
                                for (uint32_t j = 1; j < half; ++j) {
                                    even_sel[j] = bit_or(dec[2 * j - 1], dec[2 * j]);
                                }
                                even_sel[half] = try_clamped ? bit_or(dec[M - 1], dec[M]) : dec[M - 1];

                                std::vector<SigBit> odd_sel(half);
                                for (uint32_t j = 0; j < half; ++j) {
                                    // (cond == 2j) | (cond == 2j+1) is the trie node above bit 0!
                                    odd_sel[j] = trie_match(2 * j, 1, trie_match);
                                }

                                // Compute any_hit = (cond < K) cleanly via odd_sel (+ dec[M] if clamped).
                                std::vector<SigBit> hit_terms = odd_sel;
                                if (try_clamped) hit_terms.push_back(dec[M]);
                                SigBit any_hit = balanced_or(std::move(hit_terms));

                                const SigSpec def0_s =
                                    def_state.contains(w0) ? def_state.at(w0) : mod.wire_sig(w0);
                                const SigSpec def1_s =
                                    def_state.contains(w1) ? def_state.at(w1) : mod.wire_sig(w1);
                                auto def0_b = def0_s.to_bits();
                                auto def1_b = def1_s.to_bits();
                                SigBit s0 = eff_cond.bit(0);
                                SigBit s1 = try_clamped ? bit_or(s0, dec[M]) : s0;

                                std::vector<SigBit> out0(ww), out1(ww);
                                for (uint32_t bit = 0; bit < ww; ++bit) {
                                    std::vector<SigBit> eterms, oterms;
                                    eterms.reserve(half + 1);
                                    oterms.reserve(half);
                                    for (uint32_t j = 0; j <= half; ++j) {
                                        const SigBit& tv = tbl[2 * j][bit];
                                        if (tv.is_const() && tv.constant == Bit::Zero) continue;
                                        if (tv.is_const() && tv.constant == Bit::One) eterms.push_back(even_sel[j]);
                                        else eterms.push_back(bit_and(even_sel[j], tv));
                                    }
                                    for (uint32_t j = 0; j < half; ++j) {
                                        const SigBit& tv = tbl[2 * j + 1][bit];
                                        if (tv.is_const() && tv.constant == Bit::Zero) continue;
                                        if (tv.is_const() && tv.constant == Bit::One) oterms.push_back(odd_sel[j]);
                                        else oterms.push_back(bit_and(odd_sel[j], tv));
                                    }
                                    SigBit ev = balanced_or(std::move(eterms));
                                    SigBit ov = balanced_or(std::move(oterms));
                                    SigBit h0 = bit_mux(ev, ov, s0);
                                    SigBit h1 = bit_mux(ov, ev, s1);
                                    out0[bit] = bit_mux(def0_b[bit], h0, any_hit);
                                    out1[bit] = bit_mux(def1_b[bit], h1, any_hit);
                                }
                                merged[w0] = SigSpec::from_bits(out0);
                                merged[w1] = SigSpec::from_bits(out1);
                                paired_done.insert(w0);
                                paired_done.insert(w1);
                                break;
                            }
                        }
                    }
                }

                for (WireId wid : all_keys) {
                    if (paired_done.contains(wid)) continue;
                    const SigSpec def_sig = def_state.contains(wid) ? def_state.at(wid) : mod.wire_sig(wid);
                    auto def_bits = def_sig.to_bits();
                    const uint32_t w = static_cast<uint32_t>(def_bits.size());

                    // Pre-extract bit vectors for non-default cases that modify `wid`.
                    std::vector<std::vector<SigBit>> case_bits(sw.cases.size());
                    std::vector<std::vector<uint32_t>> bit_diff_cases(w);
                    for (size_t i = 0; i < sw.cases.size(); ++i) {
                        if (static_cast<int>(i) == default_idx) continue;
                        auto cit = case_states[i].find(wid);
                        if (cit == case_states[i].end() || cit->second == def_sig) continue;
                        case_bits[i] = cit->second.to_bits();
                        for (uint32_t b = 0; b < w; ++b) {
                            if (case_bits[i][b] != def_bits[b]) {
                                bit_diff_cases[b].push_back(static_cast<uint32_t>(i));
                            }
                        }
                    }

                    std::vector<SigBit> cur_bits = def_bits;
                    std::vector<bool> handled(w, false);

                    // 1. Multi-case bits (diff_cnt >= 2):
                    //    - Wide dense muxes (w >= 16, cond_w in 3..6): dense shared 1-hot decoder.
                    //    - Wide sparse/deep muxes (w >= 16, cond_w > 6, dcases >= 6): shared sparse
                    //      binary trie decoder + balanced OR-of-ANDs (maps to AOI22/NAND4/NOR4
                    //      instead of a bloated 1024-entry Shannon GMux tree!).
                    //    - Narrow dense tables: O(log2 N) Shannon binary mux tree.
                    //    - Sparse switches (>= 3 cases): balanced 1-hot OR using shared trie selects.
                    const bool use_wide_onehot =
                        shannon_ok && (w >= 16u) && (cond_w >= 3u) && (cond_w <= 6u);
                    const bool use_wide_sparse_onehot =
                        use_trie_decode && (w >= 16u) && (cond_w > 6u);
                    std::vector<SigBit> shared_dec;
                    auto ensure_shared_dec = [&]() {
                        if (!shared_dec.empty()) return;
                        shared_dec = {SigBit::from_const(Bit::One)};
                        // Iterate MSB -> LSB so shared_dec[v] matches exact binary value `v`!
                        for (uint32_t lvl = cond_w; lvl-- > 0;) {
                            const SigBit sb  = eff_cond.bit(lvl);
                            const SigBit nsb = bit_not(sb);
                            std::vector<SigBit> next_dec;
                            next_dec.reserve(shared_dec.size() * 2);
                            for (const auto& d : shared_dec) {
                                next_dec.push_back(bit_and(d, nsb));
                                next_dec.push_back(bit_and(d, sb));
                            }
                            shared_dec = std::move(next_dec);
                        }
                    };

                    for (uint32_t b = 0; b < w; ++b) {
                        const auto& dcases = bit_diff_cases[b];
                        if (dcases.size() < 2) continue;

                        if (use_wide_onehot && dcases.size() >= 6) {
                            ensure_shared_dec();
                            const size_t table_sz = size_t{1} << cond_w;
                            std::vector<SigBit> terms;
                            terms.reserve(table_sz);
                            for (size_t v = 0; v < table_sz; ++v) {
                                int ci = val_to_case[v];
                                SigBit val = (ci >= 0 && !case_bits[ci].empty()) ? case_bits[ci][b]
                                                                                 : def_bits[b];
                                if (val.is_const() && val.constant == Bit::Zero) continue;
                                if (val.is_const() && val.constant == Bit::One) {
                                    terms.push_back(shared_dec[v]);
                                } else {
                                    terms.push_back(bit_and(shared_dec[v], val));
                                }
                            }
                            cur_bits[b] = balanced_or(std::move(terms));
                            handled[b]  = true;
                        } else if (shannon_ok && !(use_wide_sparse_onehot && dcases.size() >= 6)) {
                            const size_t table_sz = size_t{1} << cond_w;
                            std::vector<SigBit> row(table_sz, def_bits[b]);
                            for (size_t v = 0; v < table_sz; ++v) {
                                int ci = val_to_case[v];
                                if (ci >= 0 && !case_bits[ci].empty()) {
                                    row[v] = case_bits[ci][b];
                                }
                            }
                            for (uint32_t lvl = 0; lvl < cond_w; ++lvl) {
                                const SigBit s = eff_cond.bit(lvl);
                                const size_t half = row.size() >> 1;
                                std::vector<SigBit> next(half);
                                for (size_t j = 0; j < half; ++j) {
                                    next[j] = bit_mux(row[2 * j], row[2 * j + 1], s);
                                }
                                row = std::move(next);
                            }
                            cur_bits[b] = row[0];
                            handled[b]  = true;
                        } else if (dcases.size() >= 3) {
                            std::vector<SigBit> hit_sels;
                            std::vector<SigBit> val_terms;
                            hit_sels.reserve(dcases.size());
                            val_terms.reserve(dcases.size());
                            for (uint32_t ci : dcases) {
                                SigBit sb_sel = get_case_sel(ci).bit(0);
                                hit_sels.push_back(sb_sel);
                                const SigBit& cb = case_bits[ci][b];
                                if (cb.is_const() && cb.constant == Bit::Zero) continue;
                                if (cb.is_const() && cb.constant == Bit::One) {
                                    val_terms.push_back(sb_sel);
                                } else {
                                    val_terms.push_back(bit_and(sb_sel, cb));
                                }
                            }
                            SigBit hit_val = balanced_or(std::move(val_terms));
                            if (def_bits[b].is_const() && def_bits[b].constant == Bit::Zero) {
                                cur_bits[b] = hit_val;
                            } else {
                                SigBit any_hit = balanced_or(std::move(hit_sels));
                                cur_bits[b] = bit_mux(def_bits[b], hit_val, any_hit);
                            }
                            handled[b] = true;
                        }
                    }

                    // 2. Remaining bits (single-case slices such as regfile write enables, or 2-case
                    //    sparse bits): keep slice-exact Mux(def, val, sel_i) to preserve ICG / EDFQ!
                    for (int i = static_cast<int>(sw.cases.size()) - 1; i >= 0; --i) {
                        if (i == default_idx || case_bits[i].empty()) continue;
                        const auto& c_bits = case_bits[i];

                        uint32_t b = 0;
                        while (b < w) {
                            if (handled[b] || c_bits[b] == def_bits[b]) {
                                ++b;
                                continue;
                            }
                            uint32_t e = b;
                            while (e < w && !handled[e] && c_bits[e] != def_bits[e]) ++e;
                            SigSpec d0 = SigSpec::from_bits(std::vector<SigBit>(cur_bits.begin() + b, cur_bits.begin() + e));
                            SigSpec d1 = SigSpec::from_bits(std::vector<SigBit>(c_bits.begin() + b, c_bits.begin() + e));
                            SigSpec m  = emit_mux(mod, get_case_sel(static_cast<size_t>(i)), d0, d1);
                            auto mb    = m.to_bits();
                            for (uint32_t k = 0; k < e - b; ++k) cur_bits[b + k] = mb[k];
                            b = e;
                        }
                    }
                    merged[wid] = SigSpec::from_bits(cur_bits);
                }
            } else {
                // General priority-encoded switch: fold non-default cases in reverse order.
                for (int i = static_cast<int>(sw.cases.size()) - 1; i >= 0; --i) {
                    if (i == default_idx) continue;
                    SigSpec sel = build_case_match(mod, sw.cond, sw.cases[i].compare);

                    // Collect union of keys present in merged or this case.
                    std::set<WireId> keys;
                    for (const auto& [k, _] : merged) keys.insert(k);
                    for (const auto& [k, _] : case_states[i]) keys.insert(k);

                    for (WireId wid : keys) {
                        const SigSpec d0 = merged.contains(wid) ? merged[wid] : mod.wire_sig(wid);
                        const SigSpec d1 = case_states[i].contains(wid)
                                               ? case_states[i][wid]
                                               : mod.wire_sig(wid);
                        merged[wid] = emit_mux(mod, sel, d0, d1);
                    }
                }
            }
            state = std::move(merged);
        }
    }
}

void lower_process(Module& mod, const Process& proc, PassResult& res) {
    // 1. Evaluate root decision tree into final next-state signals, tracking exact assigned bit slices.
    std::set<WireId> targets;
    std::map<WireId, std::vector<bool>> assigned_bits;
    collect_targets(proc.root_body, targets, assigned_bits, mod);

    StateMap state;
    for (WireId wid : targets) {
        // Initial value before any branch executes (self-hold for clocked procs,
        // or previous value if partially assigned).
        state[wid] = mod.wire_sig(wid);
    }
    lower_stmts(mod, proc.root_body, state);

    // Helper: check if a specific wire bit was assigned inside this process's root_body.
    auto bit_was_assigned = [&](const SigBit& sb) -> bool {
        if (!sb.is_wire()) return false;
        auto it = assigned_bits.find(*sb.wire);
        if (it == assigned_bits.end() || sb.offset >= it->second.size()) return false;
        return it->second[sb.offset];
    };

    // Helper: substitute references to a wire updated in root_body with its final value.
    auto resolve_rhs = [&](const SigSpec& rhs) -> SigSpec {
        std::vector<SigBit> bits = rhs.to_bits();
        for (auto& b : bits) {
            if (b.is_wire()) {
                auto it = state.find(*b.wire);
                if (it != state.end()) {
                    b = it->second.bit(b.offset);
                }
            }
        }
        return SigSpec::from_bits(bits);
    };

    // Build bit -> Mux / Not cell lookup for transparent latch inference on self-hold muxes
    // (e.g. `always_latch if (en) q = d;` or `always_latch if (!gn) q = d;`).
    std::map<std::pair<WireId, uint32_t>, size_t> bit_to_cell_idx;
    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
        const Cell& c = mod.cells[ci];
        if ((c.kind != CellKind::Mux && c.kind != CellKind::Not && c.kind != CellKind::LogicNot) ||
            !c.has_port("Y")) {
            continue;
        }
        auto ybits = c.port("Y").to_bits();
        for (size_t k = 0; k < ybits.size(); ++k) {
            if (ybits[k].is_wire()) bit_to_cell_idx[{*ybits[k].wire, ybits[k].offset}] = ci;
        }
    }

    auto make_inv_bit = [&](const SigBit& in) -> SigBit {
        WireId w = mod.add_temp_wire("latch_inv", 1);
        mod.add_anon_cell("latch_inv", CellKind::Not,
                          {{"A", SigSpec(in)}, {"Y", mod.wire_sig(w)}},
                          {{"WIDTH", ConstBits::from_uint(1, 32)}});
        return SigBit::from_wire(w, 0);
    };
    auto make_or_bit = [&](const SigBit& a, const SigBit& b) -> SigBit {
        WireId w = mod.add_temp_wire("latch_en_or", 1);
        mod.add_anon_cell("latch_en_or", CellKind::Or,
                          {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod.wire_sig(w)}},
                          {{"WIDTH", ConstBits::from_uint(1, 32)}});
        return SigBit::from_wire(w, 0);
    };
    auto make_mux1_bit = [&](const SigBit& s, const SigBit& a, const SigBit& b) -> SigBit {
        WireId w = mod.add_temp_wire("latch_d_mux", 1);
        mod.add_anon_cell("latch_d_mux", CellKind::Mux,
                          {{"S", SigSpec(s)}, {"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod.wire_sig(w)}},
                          {{"WIDTH", ConstBits::from_uint(1, 32)}});
        return SigBit::from_wire(w, 0);
    };

    auto extract_latch_bit = [&](const SigBit& cur, const SigBit& q_bit,
                                 SigBit& en_out, SigBit& d_out, bool& en_pos_out,
                                 int depth, auto& self) -> bool {
        if (depth > 8 || !cur.is_wire()) return false;
        auto it = bit_to_cell_idx.find({*cur.wire, cur.offset});
        if (it == bit_to_cell_idx.end()) return false;
        const Cell& mc = mod.cells[it->second];
        if (mc.kind != CellKind::Mux) return false;
        auto ybits = mc.port("Y").to_bits();
        auto abits = mc.port("A").to_bits();
        auto bbits = mc.port("B").to_bits();
        size_t pos = ybits.size();
        for (size_t k = 0; k < ybits.size(); ++k) {
            if (ybits[k] == cur) { pos = k; break; }
        }
        if (pos >= abits.size() || pos >= bbits.size()) return false;
        SigBit s = mc.port("S").bit(0);
        SigBit a = abits[pos];
        SigBit b = bbits[pos];

        if (a == q_bit && !(b == q_bit)) {
            en_out = s; d_out = b; en_pos_out = true;
            return true;
        }
        if (b == q_bit && !(a == q_bit)) {
            en_out = s; d_out = a; en_pos_out = false;
            return true;
        }
        SigBit en_in, d_in;
        bool pos_in = true;
        if (!(b == q_bit) && self(a, q_bit, en_in, d_in, pos_in, depth + 1, self)) {
            SigBit en_hi = pos_in ? en_in : make_inv_bit(en_in);
            en_out = make_or_bit(s, en_hi);
            d_out  = make_mux1_bit(s, d_in, b);
            en_pos_out = true;
            return true;
        }
        if (!(a == q_bit) && self(b, q_bit, en_in, d_in, pos_in, depth + 1, self)) {
            SigBit en_hi = pos_in ? en_in : make_inv_bit(en_in);
            SigBit not_s = make_inv_bit(s);
            en_out = make_or_bit(not_s, en_hi);
            d_out  = make_mux1_bit(s, a, d_in);
            en_pos_out = true;
            return true;
        }
        return false;
    };

    // Helper: connect only assigned slices of (lhs, rhs) to prevent self-loop / multi-driver on
    // untouched elements of partially-assigned arrays, and lower self-hold muxes into Dlatch cells.
    auto connect_assigned_slices = [&](const SigSpec& lhs, const SigSpec& rhs) {
        auto lb = lhs.to_bits();
        auto rb = rhs.to_bits();
        const size_t n = std::min(lb.size(), rb.size());
        size_t i = 0;
        while (i < n) {
            if (!bit_was_assigned(lb[i]) && lb[i] == rb[i]) {
                ++i;
                continue;
            }
            // Check for transparent latch self-hold pattern on this bit.
            SigBit en_b, d_b;
            bool en_pos = true;
            if (lb[i].is_wire() &&
                extract_latch_bit(rb[i], lb[i], en_b, d_b, en_pos, 0, extract_latch_bit)) {
                // Unwrap `if (!gn) q = d;` so active-low enables map natively to DLL cells.
                if (en_pos && en_b.is_wire()) {
                    auto nit = bit_to_cell_idx.find({*en_b.wire, en_b.offset});
                    if (nit != bit_to_cell_idx.end()) {
                        const Cell& nc = mod.cells[nit->second];
                        if ((nc.kind == CellKind::Not || nc.kind == CellKind::LogicNot) &&
                            nc.has_port("A") && nc.port("A").width() == 1) {
                            en_b   = nc.port("A").bit(0);
                            en_pos = false;
                        }
                    }
                }
                const Wire& qw = mod.wires[*lb[i].wire];
                std::string lname = qw.name + "_latch";
                if (qw.width > 1) lname += "_" + std::to_string(lb[i].offset);
                mod.add_cell(lname, CellKind::Dlatch,
                             {{"EN", SigSpec(en_b)}, {"D", SigSpec(d_b)}, {"Q", SigSpec(lb[i])}},
                             {{"WIDTH", ConstBits::from_uint(1, 32)},
                              {"EN_POLARITY", ConstBits::from_uint(en_pos ? 1 : 0, 1)}});
                res.changed = true;
                ++i;
                continue;
            }
            size_t j = i;
            while (j < n && (bit_was_assigned(lb[j]) || lb[j] != rb[j])) {
                if (j > i && lb[j].is_wire()) {
                    SigBit te, td;
                    bool tp = true;
                    if (extract_latch_bit(rb[j], lb[j], te, td, tp, 0, extract_latch_bit)) break;
                }
                ++j;
            }
            mod.connect(SigSpec::from_bits(std::vector<SigBit>(lb.begin() + i, lb.begin() + j)),
                        SigSpec::from_bits(std::vector<SigBit>(rb.begin() + i, rb.begin() + j)));
            i = j;
        }
    };

    // 2. If there are no sync rules, treat root_body as combinational.
    if (proc.syncs.empty()) {
        for (const auto& [wid, val] : state) {
            connect_assigned_slices(mod.wire_sig(wid), val);
        }
        return;
    }

    // Separate combinational, clock-edge, and async-reset sync rules.
    const ProcSync* clk_sync  = nullptr;
    const ProcSync* arst_sync = nullptr;
    bool has_always = false;

    for (const auto& s : proc.syncs) {
        if (s.kind == SyncKind::Always) {
            has_always = true;
            for (const auto& act : s.actions) {
                connect_assigned_slices(act.lhs, resolve_rhs(act.rhs));
            }
        } else if (s.kind == SyncKind::Posedge || s.kind == SyncKind::Negedge) {
            if (!clk_sync) {
                clk_sync = &s;
            } else if (!arst_sync) {
                arst_sync = &s;
            } else {
                res.warnings.push_back("process " + proc.name +
                                       ": extra edge sync ignored");
            }
        } else if (s.kind == SyncKind::High || s.kind == SyncKind::Low) {
            if (!arst_sync) arst_sync = &s;
        }
    }

    if (!clk_sync) {
        if (!has_always) {
            res.warnings.push_back("process " + proc.name +
                                   ": level-only sync not yet lowered to latches");
        }
        return;
    }

    // Build per-bit lookup for async reset values across ALL chunks (handles concatenated LHS
    // such as `{mon, data} <= {N{1'b0}}` as well as partial-slice async reset assignments!).
    std::map<WireId, std::vector<std::optional<Bit>>> arst_bit_values;
    if (arst_sync) {
        for (const auto& act : arst_sync->actions) {
            auto lhs_bits = act.lhs.to_bits();
            auto rhs_bits = act.rhs.to_bits();
            const size_t cnt = std::min(lhs_bits.size(), rhs_bits.size());
            for (size_t k = 0; k < cnt; ++k) {
                if (lhs_bits[k].is_wire() && rhs_bits[k].is_const()) {
                    const WireId wid = *lhs_bits[k].wire;
                    auto& vec = arst_bit_values[wid];
                    if (vec.empty()) vec.resize(mod.wires[wid].width);
                    if (lhs_bits[k].offset < vec.size()) {
                        vec[lhs_bits[k].offset] = rhs_bits[k].constant;
                    }
                }
            }
        }
    }

    const bool clk_pos = (clk_sync->kind == SyncKind::Posedge);

    for (const auto& act : clk_sync->actions) {
        SigSpec d_sig = resolve_rhs(act.rhs);
        SigSpec q_sig = act.lhs;

        auto d_bits = d_sig.to_bits();
        auto q_bits = q_sig.to_bits();
        const size_t n = std::min(d_bits.size(), q_bits.size());

        auto bit_arst = [&](size_t idx) -> std::optional<Bit> {
            if (!arst_sync || !q_bits[idx].is_wire()) return std::nullopt;
            auto it = arst_bit_values.find(*q_bits[idx].wire);
            if (it == arst_bit_values.end() || q_bits[idx].offset >= it->second.size()) {
                return std::nullopt;
            }
            return it->second[q_bits[idx].offset];
        };

        // Emit Dff/Adff strictly for bit slices actually assigned by this process!
        // Untouched slices (e.g. other elements of an array in a generate-for loop) have
        // d_bits[k] == q_bits[k] and !bit_was_assigned(q_bits[k]), so they belong to their own process.
        auto slice_active = [&](size_t idx) -> bool {
            if (d_bits[idx] != q_bits[idx]) return true;
            if (bit_was_assigned(q_bits[idx])) return true;
            if (bit_arst(idx).has_value()) return true;
            return false;
        };

        size_t i = 0;
        while (i < n) {
            if (!slice_active(i)) {
                ++i;
                continue;
            }
            const bool has_arst = bit_arst(i).has_value();
            size_t j = i;
            while (j < n && slice_active(j) && (bit_arst(j).has_value() == has_arst)) ++j;

            SigSpec sub_d = SigSpec::from_bits(std::vector<SigBit>(d_bits.begin() + i, d_bits.begin() + j));
            SigSpec sub_q = SigSpec::from_bits(std::vector<SigBit>(q_bits.begin() + i, q_bits.begin() + j));

            if (arst_sync && has_arst) {
                const bool arst_pos =
                    (arst_sync->kind == SyncKind::Posedge || arst_sync->kind == SyncKind::High);
                std::vector<Bit> arst_bits;
                arst_bits.reserve(j - i);
                for (size_t k = i; k < j; ++k) arst_bits.push_back(*bit_arst(k));
                ConstBits sub_arst(std::move(arst_bits));
                mod.add_anon_cell("adff", CellKind::Adff,
                                  {
                                      {"CLK", clk_sync->signal},
                                      {"ARST", arst_sync->signal},
                                      {"D", sub_d},
                                      {"Q", sub_q},
                                  },
                                  {
                                      {"CLK_POLARITY", ConstBits::from_bool(clk_pos)},
                                      {"ARST_POLARITY", ConstBits::from_bool(arst_pos)},
                                      {"ARST_VALUE", std::move(sub_arst)},
                                  },
                                  {}, proc.loc);
            } else {
                mod.add_anon_cell("dff", CellKind::Dff,
                                  {
                                      {"CLK", clk_sync->signal},
                                      {"D", sub_d},
                                      {"Q", sub_q},
                                  },
                                  {
                                      {"CLK_POLARITY", ConstBits::from_bool(clk_pos)},
                                  },
                                  {}, proc.loc);
            }
            i = j;
        }
    }
}

} // namespace

PassResult ProcLowerPass::run(ir::Design& design) {
    PassResult res;
    for (auto& mod : design.modules) {
        if (mod.processes.empty()) continue;
        auto procs = std::move(mod.processes);
        mod.processes.clear();
        for (const auto& proc : procs) {
            lower_process(mod, proc, res);
        }
        res.changed = true;
    }
    return res;
}

} // namespace neo::passes
