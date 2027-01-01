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

#include "neo/passes/extract_fa.hpp"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

namespace {

using namespace neo::ir;

struct BitKey {
    WireId wire;
    uint32_t offset;
    bool operator==(const BitKey&) const = default;
    bool operator<(const BitKey& o) const {
        return wire != o.wire ? wire < o.wire : offset < o.offset;
    }
};

struct BitKeyHash {
    size_t operator()(const BitKey& k) const {
        return (static_cast<size_t>(k.wire) << 16) ^ static_cast<size_t>(k.offset);
    }
};

struct SigBitCanon {
    bool is_wire = false;
    WireId wire  = 0;
    uint32_t off = 0;
    Bit cbit     = Bit::Zero;

    static SigBitCanon from(const SigBit& sb) {
        if (sb.is_wire()) return {true, *sb.wire, sb.offset, Bit::Zero};
        return {false, 0, 0, sb.constant};
    }
    bool operator==(const SigBitCanon&) const = default;
    bool operator<(const SigBitCanon& o) const {
        if (is_wire != o.is_wire) return is_wire < o.is_wire;
        if (!is_wire) return cbit < o.cbit;
        return wire != o.wire ? wire < o.wire : off < o.off;
    }
};

struct UnorderedPair {
    SigBitCanon a, b;
    static UnorderedPair make(const SigBit& x, const SigBit& y) {
        auto cx = SigBitCanon::from(x);
        auto cy = SigBitCanon::from(y);
        if (cy < cx) std::swap(cx, cy);
        return {cx, cy};
    }
    bool operator==(const UnorderedPair&) const = default;
};

struct UnorderedPairHash {
    size_t operator()(const UnorderedPair& p) const {
        size_t h1 = (static_cast<size_t>(p.a.wire) << 16) ^ p.a.off ^ (p.a.is_wire ? 0 : 0x5555);
        size_t h2 = (static_cast<size_t>(p.b.wire) << 16) ^ p.b.off ^ (p.b.is_wire ? 0 : 0xAAAA);
        return h1 * 2654435761ULL ^ (h2 * 2246822519ULL);
    }
};

struct UnorderedTriple {
    SigBitCanon a, b, c;
    static UnorderedTriple make(const SigBit& x, const SigBit& y, const SigBit& z) {
        std::array<SigBitCanon, 3> arr = {SigBitCanon::from(x), SigBitCanon::from(y),
                                          SigBitCanon::from(z)};
        std::sort(arr.begin(), arr.end());
        return {arr[0], arr[1], arr[2]};
    }
    bool operator==(const UnorderedTriple&) const = default;
};

struct UnorderedTripleHash {
    size_t operator()(const UnorderedTriple& t) const {
        size_t h1 = (static_cast<size_t>(t.a.wire) << 16) ^ t.a.off;
        size_t h2 = (static_cast<size_t>(t.b.wire) << 16) ^ t.b.off;
        size_t h3 = (static_cast<size_t>(t.c.wire) << 16) ^ t.c.off;
        return (h1 * 2654435761ULL) ^ (h2 * 2246822519ULL) ^ (h3 * 3266489917ULL);
    }
};

bool extract_module(Module& mod, ExtractFaStats& stats) {
    // 1. Build alias resolution map from continuous connections (lhs -> rhs) and GBuf cells.
    std::unordered_map<BitKey, SigBit, BitKeyHash> alias;
    for (const auto& conn : mod.connections) {
        auto lb = conn.lhs.to_bits();
        auto rb = conn.rhs.to_bits();
        for (size_t i = 0; i < lb.size(); ++i) {
            if (lb[i].is_wire()) {
                alias[BitKey{*lb[i].wire, lb[i].offset}] = rb[i];
            }
        }
    }
    for (const auto& c : mod.cells) {
        if (c.kind == CellKind::GBuf) {
            SigBit y = c.port("Y").bit(0);
            if (y.is_wire()) alias[BitKey{*y.wire, y.offset}] = c.port("A").bit(0);
        }
    }

    auto resolve = [&](SigBit sb) -> SigBit {
        for (int depth = 0; depth < 32 && sb.is_wire(); ++depth) {
            auto it = alias.find(BitKey{*sb.wire, sb.offset});
            if (it == alias.end() || it->second == sb) break;
            sb = it->second;
        }
        return sb;
    };

    std::unordered_map<BitKey, size_t, BitKeyHash> driver_cell;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const Cell& c = mod.cells[i];
        // Skip gates tagged as intentionally dissolved critical arithmetic (`arith_src_id != 0`)
        // so `extract_fa` never re-packs promoted critical CSA stages back into opaque `FA_X1`.
        if (c.arith_src_id != 0) continue;
        if (c.kind == CellKind::GAnd || c.kind == CellKind::GOr || c.kind == CellKind::GXor) {
            SigBit y = c.port("Y").bit(0);
            if (y.is_wire()) driver_cell[BitKey{*y.wire, y.offset}] = i;
        }
    }

    auto find_driver = [&](const SigBit& sb, CellKind want_kind) -> int {
        SigBit r = resolve(sb);
        if (!r.is_wire()) return -1;
        auto it = driver_cell.find(BitKey{*r.wire, r.offset});
        if (it == driver_cell.end()) return -1;
        if (mod.cells[it->second].kind != want_kind) return -1;
        return static_cast<int>(it->second);
    };

    // 2. Index all 3-input XOR chains: sum = (a ^ b) ^ c
    struct FaSumCand {
        size_t sum_cell = 0;
        SigBit a, b, c;
        SigBit x1_sig; // intermediate a ^ b wire
        SigBit sum_out;
    };
    std::unordered_map<UnorderedTriple, std::vector<FaSumCand>, UnorderedTripleHash> sum3_map;

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const Cell& c = mod.cells[i];
        if (c.kind != CellKind::GXor) continue;
        SigBit in0 = resolve(c.port("A").bit(0));
        SigBit in1 = resolve(c.port("B").bit(0));
        SigBit out = c.port("Y").bit(0);

        // Check if either input is itself driven by a GXor(a, b).
        for (int side = 0; side < 2; ++side) {
            SigBit x1_cand = (side == 0) ? in0 : in1;
            SigBit third   = (side == 0) ? in1 : in0;
            int x1_idx = find_driver(x1_cand, CellKind::GXor);
            if (x1_idx < 0) continue;
            SigBit a = resolve(mod.cells[x1_idx].port("A").bit(0));
            SigBit b = resolve(mod.cells[x1_idx].port("B").bit(0));
            if (a == b || a == third || b == third) continue;
            UnorderedTriple key = UnorderedTriple::make(a, b, third);
            sum3_map[key].push_back(FaSumCand{i, a, b, third, x1_cand, out});
        }
    }

    // 3. Scan all GOr cells to find Full-Adder carries (both forms):
    //    Form 1: (a & b) | (c & (a ^ b))  [classic C32 & bitblast full_adder]
    //    Form 2: ((a & b) | (b & c)) | (a & c)  [3-term majority]
    std::vector<bool> replaced(mod.cells.size(), false);
    struct NewFa { SigBit a, b, ci, s, co; };
    struct NewHa { SigBit a, b, s, co; };
    std::vector<NewFa> new_fas;
    std::vector<NewHa> new_has;

    auto try_extract_fa_carry = [&](size_t or_idx, UnorderedTriple& key_out) -> bool {
        const Cell& oc = mod.cells[or_idx];
        SigBit o0 = resolve(oc.port("A").bit(0));
        SigBit o1 = resolve(oc.port("B").bit(0));

        // Form 1: AND(a, b) | AND(c, XOR(a, b))
        int a0 = find_driver(o0, CellKind::GAnd);
        int a1 = find_driver(o1, CellKind::GAnd);
        if (a0 >= 0 && a1 >= 0) {
            for (int flip = 0; flip < 2; ++flip) {
                const Cell& cab = mod.cells[flip == 0 ? a0 : a1];
                const Cell& ccx = mod.cells[flip == 0 ? a1 : a0];
                SigBit ab0 = resolve(cab.port("A").bit(0));
                SigBit ab1 = resolve(cab.port("B").bit(0));
                UnorderedPair ab_pair = UnorderedPair::make(ab0, ab1);

                SigBit cx0 = resolve(ccx.port("A").bit(0));
                SigBit cx1 = resolve(ccx.port("B").bit(0));
                for (int s = 0; s < 2; ++s) {
                    SigBit xcand = (s == 0) ? cx0 : cx1;
                    SigBit third = (s == 0) ? cx1 : cx0;
                    int xidx = find_driver(xcand, CellKind::GXor);
                    if (xidx < 0) continue;
                    SigBit xa = resolve(mod.cells[xidx].port("A").bit(0));
                    SigBit xb = resolve(mod.cells[xidx].port("B").bit(0));
                    if (UnorderedPair::make(xa, xb) == ab_pair) {
                        key_out = UnorderedTriple::make(ab0, ab1, third);
                        return true;
                    }
                }
            }
        }

        // Form 2: OR(OR(AND(a,b), AND(b,c)), AND(a,c))
        for (int flip = 0; flip < 2; ++flip) {
            int sub_or = find_driver(flip == 0 ? o0 : o1, CellKind::GOr);
            int and2   = find_driver(flip == 0 ? o1 : o0, CellKind::GAnd);
            if (sub_or < 0 || and2 < 0) continue;
            int and0 = find_driver(mod.cells[sub_or].port("A").bit(0), CellKind::GAnd);
            int and1 = find_driver(mod.cells[sub_or].port("B").bit(0), CellKind::GAnd);
            if (and0 < 0 || and1 < 0) continue;

            std::array<UnorderedPair, 3> pairs = {
                UnorderedPair::make(resolve(mod.cells[and0].port("A").bit(0)),
                                    resolve(mod.cells[and0].port("B").bit(0))),
                UnorderedPair::make(resolve(mod.cells[and1].port("A").bit(0)),
                                    resolve(mod.cells[and1].port("B").bit(0))),
                UnorderedPair::make(resolve(mod.cells[and2].port("A").bit(0)),
                                    resolve(mod.cells[and2].port("B").bit(0))),
            };
            // Collect unique signals across the 3 AND gates; must be exactly 3 distinct signals
            // forming all 3 distinct pairs {x,y}, {y,z}, {x,z}!
            if (pairs[0] == pairs[1] || pairs[1] == pairs[2] || pairs[0] == pairs[2]) continue;
            std::vector<SigBit> uniq;
            auto add_u = [&](SigBit s) {
                for (const auto& u : uniq) if (u == s) return;
                uniq.push_back(s);
            };
            for (int k : {and0, and1, and2}) {
                add_u(resolve(mod.cells[k].port("A").bit(0)));
                add_u(resolve(mod.cells[k].port("B").bit(0)));
            }
            if (uniq.size() == 3) {
                key_out = UnorderedTriple::make(uniq[0], uniq[1], uniq[2]);
                return true;
            }
        }
        return false;
    };

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (replaced[i] || mod.cells[i].kind != CellKind::GOr) continue;
        UnorderedTriple key;
        if (!try_extract_fa_carry(i, key)) continue;
        auto it = sum3_map.find(key);
        if (it == sum3_map.end()) continue;

        for (const auto& sc : it->second) {
            if (replaced[sc.sum_cell]) continue;
            replaced[sc.sum_cell] = true;
            replaced[i]           = true;
            new_fas.push_back(NewFa{sc.a, sc.b, sc.c, sc.sum_out, mod.cells[i].port("Y").bit(0)});
            ++stats.extracted_fas;
            break;
        }
    }

    // 4. Scan remaining unreplaced, truly-live GXor(a, b) + GAnd(a, b) pairs for Half Adders ($_HA_).
    //    Compute true backward liveness from primary outputs, sequential cells, non-generic cells,
    //    and new_fas inputs so dead intermediate gates of extracted FAs (like a^b, a&b, sub-ORs)
    //    are NOT falsely matched as Half Adders.
    std::unordered_map<BitKey, size_t, BitKeyHash> any_driver;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (replaced[i]) continue;
        const Cell& c = mod.cells[i];
        for (const char* op : {"Y", "Q", "S", "CO"}) {
            if (c.has_port(op)) {
                for (const auto& sb : c.port(op).to_bits()) {
                    if (sb.is_wire()) any_driver[BitKey{*sb.wire, sb.offset}] = i;
                }
            }
        }
    }

    std::vector<bool> live_cell(mod.cells.size(), false);
    std::vector<SigBit> worklist;
    auto push_sig = [&](const SigBit& sb) {
        if (sb.is_wire()) worklist.push_back(sb);
    };

    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut) {
            for (uint32_t b = 0; b < w.width; ++b) push_sig(SigBit::from_wire(w.id, b));
        }
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (replaced[i]) continue;
        const Cell& c = mod.cells[i];
        const bool is_root =
            (c.kind == CellKind::GDff || c.kind == CellKind::GSdff || c.kind == CellKind::GAdff ||
             c.kind == CellKind::GFa  || c.kind == CellKind::GHa   || !is_generic_gate(c.kind));
        if (is_root) {
            live_cell[i] = true;
            for (const auto& [pname, sig] : c.ports) {
                if (pname == "Y" || pname == "Q" || pname == "S" || pname == "CO") continue;
                for (const auto& sb : sig.to_bits()) push_sig(sb);
            }
        }
    }
    for (const auto& fa : new_fas) {
        push_sig(fa.a);
        push_sig(fa.b);
        push_sig(fa.ci);
    }

    std::unordered_set<BitKey, BitKeyHash> visited_bits;
    while (!worklist.empty()) {
        SigBit sb = worklist.back();
        worklist.pop_back();
        SigBit r = resolve(sb);
        for (const SigBit& cand : {sb, r}) {
            if (!cand.is_wire()) continue;
            BitKey bk{*cand.wire, cand.offset};
            if (!visited_bits.insert(bk).second) continue;
            auto it = any_driver.find(bk);
            if (it == any_driver.end()) continue;
            size_t cid = it->second;
            if (replaced[cid] || live_cell[cid]) continue;
            live_cell[cid] = true;
            const Cell& c = mod.cells[cid];
            for (const auto& [pname, sig] : c.ports) {
                if (pname == "Y" || pname == "Q" || pname == "S" || pname == "CO") continue;
                for (const auto& in_sb : sig.to_bits()) push_sig(in_sb);
            }
        }
    }

    std::unordered_map<UnorderedPair, std::vector<size_t>, UnorderedPairHash> xor2_by_pair;
    std::unordered_map<UnorderedPair, std::vector<size_t>, UnorderedPairHash> and2_by_pair;

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (replaced[i] || !live_cell[i]) continue;
        const Cell& c = mod.cells[i];
        if (c.kind == CellKind::GXor) {
            auto key = UnorderedPair::make(resolve(c.port("A").bit(0)), resolve(c.port("B").bit(0)));
            xor2_by_pair[key].push_back(i);
        } else if (c.kind == CellKind::GAnd) {
            auto key = UnorderedPair::make(resolve(c.port("A").bit(0)), resolve(c.port("B").bit(0)));
            and2_by_pair[key].push_back(i);
        }
    }

    for (const auto& [key, xors] : xor2_by_pair) {
        auto ait = and2_by_pair.find(key);
        if (ait == and2_by_pair.end()) continue;
        for (size_t xi : xors) {
            if (replaced[xi]) continue;
            for (size_t ai : ait->second) {
                if (replaced[ai]) continue;
                replaced[xi] = true;
                replaced[ai] = true;
                SigBit a = resolve(mod.cells[xi].port("A").bit(0));
                SigBit b = resolve(mod.cells[xi].port("B").bit(0));
                new_has.push_back(NewHa{a, b, mod.cells[xi].port("Y").bit(0),
                                        mod.cells[ai].port("Y").bit(0)});
                ++stats.extracted_has;
                break;
            }
        }
    }

    if (new_fas.empty() && new_has.empty()) return false;

    // 5. Commit replacements: drop replaced sum/cout cells and append $_FA_ / $_HA_ cells.
    std::vector<Cell> kept;
    kept.reserve(mod.cells.size());
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (!replaced[i]) kept.push_back(std::move(mod.cells[i]));
    }
    mod.cells = std::move(kept);

    for (const auto& fa : new_fas) {
        mod.add_anon_cell("fa", CellKind::GFa, {
            {"A", SigSpec(fa.a)},
            {"B", SigSpec(fa.b)},
            {"CI", SigSpec(fa.ci)},
            {"S", SigSpec(fa.s)},
            {"CO", SigSpec(fa.co)},
        });
    }
    for (const auto& ha : new_has) {
        mod.add_anon_cell("ha", CellKind::GHa, {
            {"A", SigSpec(ha.a)},
            {"B", SigSpec(ha.b)},
            {"S", SigSpec(ha.s)},
            {"CO", SigSpec(ha.co)},
        });
    }
    mod.rebuild_indices();
    return true;
}

} // namespace

PassResult ExtractFaPass::run(ir::Design& design) {
    PassResult res;
    last_stats_ = {};
    for (auto& mod : design.modules) {
        if (!mod.processes.empty()) {
            res.ok = false;
            res.errors.push_back("module " + mod.name + ": run proc_lower and bitblast before extract_fa");
            return res;
        }
        if (extract_module(mod, last_stats_)) {
            res.changed = true;
        }
    }
    return res;
}

} // namespace neo::passes
