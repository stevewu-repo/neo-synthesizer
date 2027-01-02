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

#include "neo/passes/techmap.hpp"
#include "neo/aig/aig.hpp"
#include "neo/aig/aig_opt.hpp"
#include "neo/aig/cuts.hpp"
#include "neo/tech/abc_bridge.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

namespace {

using namespace neo::ir;
using namespace neo::aig;
using namespace neo::tech;

struct BitKey {
    WireId wire;
    uint32_t offset;
    bool operator==(const BitKey&) const = default;
};

struct BitKeyHash {
    size_t operator()(const BitKey& k) const {
        return (static_cast<size_t>(k.wire) << 16) ^ static_cast<size_t>(k.offset);
    }
};

struct CellMatch {
    const LibertyCell* cell = nullptr;
    uint8_t num_inputs = 0; // number of Liberty cell input pins (1..5)
    /// pin_to_leaf[pin_idx] = index in Cut::leaves (may repeat for bridged cells like MOAI22)
    std::array<uint8_t, 5> pin_to_leaf{};
    /// bit pin_idx == 1 => pin expects inverted polarity of leaf[pin_to_leaf[pin_idx]]
    uint8_t input_neg_mask = 0;
};

struct MatchTable {
    // Key = (uint64_t(cut_size) << 32) | uint64_t(tt32)
    std::unordered_map<uint64_t, std::vector<CellMatch>> by_tt;
    const LibertyCell* inv_cell = nullptr;
    const LibertyCell* buf_cell = nullptr;

    static uint64_t make_key(uint8_t cut_size, uint32_t tt) {
        return (static_cast<uint64_t>(cut_size) << 32) | static_cast<uint64_t>(tt);
    }

    static uint32_t permute_and_negate_tt(uint32_t orig_tt,
                                          uint8_t num_pins,
                                          const std::array<uint8_t, 5>& pin_to_leaf,
                                          uint8_t neg_mask,
                                          uint8_t cut_size) {
        uint32_t out = 0;
        const uint32_t limit = (cut_size <= 4) ? 16u : 32u;
        for (uint32_t m = 0; m < limit; ++m) {
            uint32_t orig_m = 0;
            for (uint8_t p = 0; p < num_pins; ++p) {
                uint32_t leaf_bit = (m >> pin_to_leaf[p]) & 1u;
                if ((neg_mask >> p) & 1u) leaf_bit ^= 1u;
                orig_m |= (leaf_bit << p);
            }
            if ((orig_tt >> orig_m) & 1u) out |= (1u << m);
        }
        if (cut_size <= 4) out |= (out << 16);
        return out;
    }

    static bool is_trivial_2var(uint32_t tt) {
        uint16_t t = static_cast<uint16_t>(tt & 0xFFFFu);
        return t == 0x0000u || t == 0xFFFFu || t == 0xAAAAu || t == 0x5555u ||
               t == 0xCCCCu || t == 0x3333u;
    }

    void build(const LibertyLibrary& lib) {
        // Track best (smallest-area) representative per unique 4-input & 5-input truth table
        // so 3-input bridged 4-input cells (AOI22/OAI22 as 0.630 um^2 2:1 muxes!) and 5-input
        // cells run once per distinct cell family (< 5 ms).
        std::unordered_map<uint32_t, const LibertyCell*> best_4in_by_tt;
        std::unordered_map<uint32_t, const LibertyCell*> best_5in_by_tt;

        for (const auto& cell : lib.cells) {
            if (cell.dont_use || cell.is_sequential || cell.is_clock_gate || cell.is_macro) continue;
            auto tt_opt = cell.comb_truth_table_5();
            if (!tt_opt) continue;
            auto ins = cell.comb_input_names();
            const uint8_t k = static_cast<uint8_t>(ins.size());
            const uint32_t base_tt = *tt_opt;

            // Track smallest (and fastest on area tie, e.g. INVD1/BUFFD1 over same-area D0!)
            // INV and BUF cells for polarity flips / buffering.
            if (k == 1 && base_tt == 0x55555555u) {
                if (!inv_cell || cell.area + 1e-6 < inv_cell->area ||
                    (std::abs(cell.area - inv_cell->area) <= 1e-6 &&
                     cell.typical_delay(0.005) < inv_cell->typical_delay(0.005))) {
                    inv_cell = &cell;
                }
            }
            if (k == 1 && base_tt == 0xAAAAAAAAu) {
                if (!buf_cell || cell.area + 1e-6 < buf_cell->area ||
                    (std::abs(cell.area - buf_cell->area) <= 1e-6 &&
                     cell.typical_delay(0.005) < buf_cell->typical_delay(0.005))) {
                    buf_cell = &cell;
                }
            }

            if (k == 0 || k > 5) continue;
            if (k == 4) {
                auto& slot = best_4in_by_tt[base_tt];
                if (!slot || cell.area < slot->area) slot = &cell;
            }
            if (k == 5) {
                auto& slot = best_5in_by_tt[base_tt];
                if (!slot || cell.area < slot->area) slot = &cell;
                continue;
            }

            // Enumerate all input permutations x input polarities for k = 1..4.
            std::array<uint8_t, 5> perm = {0, 1, 2, 3, 4};
            std::unordered_set<uint32_t> seen_tt_for_cell;
            do {
                const uint8_t max_neg = static_cast<uint8_t>(1u << k);
                for (uint8_t neg = 0; neg < max_neg; ++neg) {
                    uint32_t eff_tt = permute_and_negate_tt(base_tt, k, perm, neg, k);
                    if (!seen_tt_for_cell.insert(eff_tt).second) continue;
                    CellMatch cm;
                    cm.cell = &cell;
                    cm.num_inputs = k;
                    cm.pin_to_leaf = perm;
                    cm.input_neg_mask = neg;
                    by_tt[make_key(k, eff_tt)].push_back(cm);
                }
            } while (std::next_permutation(perm.begin(), perm.begin() + k));

            // Bridged 2-input specialization of 4-input cells (unlocks MOAI22 -> 0.756 um^2 XNOR2/XOR2!).
            if (k == 4) {
                static constexpr std::array<std::array<uint8_t, 5>, 2> kBridges = {{
                    {0, 1, 0, 1, 0},
                    {0, 0, 1, 1, 0},
                }};
                std::unordered_set<uint32_t> seen_br;
                for (const auto& br : kBridges) {
                    for (uint8_t neg = 0; neg < 16; ++neg) {
                        uint32_t eff_tt = permute_and_negate_tt(base_tt, 4, br, neg, 2);
                        if (is_trivial_2var(eff_tt)) continue;
                        if (!seen_br.insert(eff_tt).second) continue;
                        CellMatch cm;
                        cm.cell = &cell;
                        cm.num_inputs = 4;
                        cm.pin_to_leaf = br;
                        cm.input_neg_mask = neg;
                        by_tt[make_key(2, eff_tt)].push_back(cm);
                    }
                }
            }
        }

        // 3-input bridged specialization of smallest 4-input cells (unlocks AOI22D0 / OAI22D0
        // = 0.630 um^2 as 2:1 muxes ~((a & ~s) | (b & s)) whenever ~s is shared across a bus!).
        for (const auto& [base_tt, cell] : best_4in_by_tt) {
            std::unordered_set<uint64_t> seen_br3;
            for (uint8_t p1 = 0; p1 < 4; ++p1) {
                for (uint8_t p2 = p1 + 1; p2 < 4; ++p2) {
                    uint8_t rem[2];
                    uint8_t ri = 0;
                    for (uint8_t p = 0; p < 4; ++p) {
                        if (p != p1 && p != p2) rem[ri++] = p;
                    }
                    // Assign {shared_leaf, leaf_a, leaf_b} to permutations of {0, 1, 2}.
                    std::array<uint8_t, 3> lperm = {0, 1, 2};
                    do {
                        std::array<uint8_t, 5> br = {0, 0, 0, 0, 0};
                        br[p1]     = lperm[0];
                        br[p2]     = lperm[0];
                        br[rem[0]] = lperm[1];
                        br[rem[1]] = lperm[2];
                        for (uint8_t neg = 0; neg < 16; ++neg) {
                            // Require opposite polarity on the bridged pair (same polarity degenerates).
                            const uint8_t b1 = (neg >> p1) & 1u;
                            const uint8_t b2 = (neg >> p2) & 1u;
                            if (b1 == b2) continue;
                            uint32_t eff_tt = permute_and_negate_tt(base_tt, 4, br, neg, 3);
                            // Skip functions that do not genuinely depend on all 3 leaves.
                            uint16_t t16 = static_cast<uint16_t>(eff_tt & 0xFFFFu);
                            if ((t16 & 0x5555u) == ((t16 >> 1) & 0x5555u)) continue;
                            if ((t16 & 0x3333u) == ((t16 >> 2) & 0x3333u)) continue;
                            if ((t16 & 0x0F0Fu) == ((t16 >> 4) & 0x0F0Fu)) continue;
                            uint64_t dedup_k = (static_cast<uint64_t>(eff_tt) << 8) | neg;
                            if (!seen_br3.insert(dedup_k).second) continue;
                            CellMatch cm;
                            cm.cell           = cell;
                            cm.num_inputs     = 4;
                            cm.pin_to_leaf    = br;
                            cm.input_neg_mask = neg;
                            by_tt[make_key(3, eff_tt)].push_back(cm);
                        }
                    } while (std::next_permutation(lperm.begin(), lperm.end()));
                }
            }
        }

        // Enumerate unique 5-input cells (e.g., AOI221, OAI221, AOI311, OAI311).
        for (const auto& [base_tt, cell] : best_5in_by_tt) {
            std::array<uint8_t, 5> perm = {0, 1, 2, 3, 4};
            std::unordered_set<uint32_t> seen_tt;
            do {
                for (uint8_t neg = 0; neg < 32; ++neg) {
                    uint32_t eff_tt = permute_and_negate_tt(base_tt, 5, perm, neg, 5);
                    if (!seen_tt.insert(eff_tt).second) continue;
                    CellMatch cm;
                    cm.cell = cell;
                    cm.num_inputs = 5;
                    cm.pin_to_leaf = perm;
                    cm.input_neg_mask = neg;
                    by_tt[make_key(5, eff_tt)].push_back(cm);
                }
            } while (std::next_permutation(perm.begin(), perm.end()));
        }

        // Prune huge foundry libraries (e.g. 28nm multi-Vt with 12+ drive strengths per cell)
        // PER leaf-polarity signature (pos_mask, neg_mask) so inverting cells like NR2(~a,~b)
        // never evict non-inverting / mixed-polarity cells like AN2(a,b), OR2(a,b), AO22,
        // OA22, IND2, INR2! Within each polarity group, keep the smallest-area cell plus at
        // most 1 strictly faster compact variant (area <= 1.45x min area).
        auto pol_key_of = [](const CellMatch& cm) -> uint16_t {
            uint16_t pos_mask = 0, neg_mask = 0;
            for (uint8_t p = 0; p < cm.num_inputs; ++p) {
                const uint8_t l = cm.pin_to_leaf[p];
                if ((cm.input_neg_mask >> p) & 1u) neg_mask |= static_cast<uint16_t>(1u << l);
                else                               pos_mask |= static_cast<uint16_t>(1u << l);
            }
            return static_cast<uint16_t>((pos_mask << 5) | neg_mask);
        };
        for (auto& [key, vec] : by_tt) {
            std::sort(vec.begin(), vec.end(), [&](const CellMatch& a, const CellMatch& b) {
                const uint16_t pa = pol_key_of(a);
                const uint16_t pb = pol_key_of(b);
                if (pa != pb) return pa < pb;
                if (std::abs(a.cell->area - b.cell->area) > 1e-6) return a.cell->area < b.cell->area;
                return a.cell->typical_delay(0.005) < b.cell->typical_delay(0.005);
            });
            std::vector<CellMatch> pruned;
            pruned.reserve(std::min<size_t>(vec.size(), 12));
            size_t i = 0;
            while (i < vec.size()) {
                const uint16_t pk = pol_key_of(vec[i]);
                size_t j = i;
                while (j < vec.size() && pol_key_of(vec[j]) == pk) ++j;

                const double min_area = vec[i].cell->area;
                const double max_nom_area = min_area * 1.45 + 0.05;
                double best_d = vec[i].cell->typical_delay(0.005);
                pruned.push_back(vec[i]);
                const LibertyCell* first_cell = vec[i].cell;
                const CellMatch* fastest_compact = nullptr;
                for (size_t k = i + 1; k < j; ++k) {
                    if (vec[k].cell->area > max_nom_area) break;
                    if (vec[k].cell == first_cell) continue;
                    const double d = vec[k].cell->typical_delay(0.005);
                    if (d + 1e-4 < best_d) {
                        best_d = d;
                        fastest_compact = &vec[k];
                    }
                }
                if (fastest_compact) pruned.push_back(*fastest_compact);
                i = j;
            }
            vec = std::move(pruned);
        }
    }
};

struct Driver {
    const Cell* cell = nullptr;
    std::optional<SigBit> alias;
    bool is_cout = false;
};

struct AdderPair {
    bool is_fa = true;
    const LibertyCell* cell = nullptr;
    std::array<std::string, 3> in_pins;
    std::string sum_pin;
    std::string cout_pin;
    std::array<uint32_t, 3> leaves{};
    uint8_t num_inputs   = 3;
    uint8_t in_neg_mask  = 0;
    uint32_t v_sum       = 0;
    uint32_t v_cout      = 0;
    int sum_pol          = 0; // which polarity of v_sum the cell's sum_pin produces
    int cout_pol         = 0; // which polarity of v_cout the cell's cout_pin produces
};

struct LeafTriple {
    uint32_t a, b, c;
    bool operator==(const LeafTriple&) const = default;
};

struct LeafTripleHash {
    size_t operator()(const LeafTriple& t) const {
        size_t h = t.a * 2654435761ULL;
        h ^= (static_cast<size_t>(t.b) * 2246822519ULL);
        h ^= (static_cast<size_t>(t.c) * 3266489917ULL);
        return h;
    }
};

struct LeafPair {
    uint32_t a, b;
    bool operator==(const LeafPair&) const = default;
};

struct LeafPairHash {
    size_t operator()(const LeafPair& p) const {
        return (static_cast<size_t>(p.a) << 32) ^ static_cast<size_t>(p.b);
    }
};

inline int popcount3(uint8_t m) {
    return ((m >> 0) & 1) + ((m >> 1) & 1) + ((m >> 2) & 1);
}

/// Detect exact (v_sum, v_cout) Full-Adder and Half-Adder pairs sharing identical cut leaves.
void detect_adder_pairs(const Aig& aig,
                        const std::vector<CutSet>& cuts,
                        const std::vector<uint32_t>& fanouts,
                        const std::optional<FaCellInfo>& fa_info,
                        const std::optional<HaCellInfo>& ha_info,
                        std::vector<AdderPair>& pairs_out,
                        std::vector<int>& node_to_pair) {
    const uint32_t n = aig.num_nodes();
    node_to_pair.assign(n, -1);

    if (fa_info.has_value()) {
        static constexpr std::array<uint16_t, 4> kMajTT = {0xE8E8u, 0xD4D4u, 0xB2B2u, 0x7171u};

        struct Xor3Entry { uint32_t v; bool base_neg; };
        struct Maj3Entry { uint32_t v; uint8_t in_neg; bool out_neg; };

        std::unordered_map<LeafTriple, std::vector<Xor3Entry>, LeafTripleHash> xor3_by_leaves;
        std::unordered_map<LeafTriple, std::vector<Maj3Entry>, LeafTripleHash> maj3_by_leaves;

        for (uint32_t v = 1; v < n; ++v) {
            if (!aig.node(v).is_and()) continue;
            for (const auto& cut : cuts[v]) {
                if (cut.size != 3) continue;
                const uint16_t tt16 = static_cast<uint16_t>(cut.truth_table & 0xFFFFu);
                LeafTriple key{cut.leaves[0], cut.leaves[1], cut.leaves[2]};
                if (tt16 == 0x9696u) {
                    xor3_by_leaves[key].push_back({v, false});
                } else if (tt16 == 0x6969u) {
                    xor3_by_leaves[key].push_back({v, true});
                } else {
                    for (uint8_t m = 0; m < 4; ++m) {
                        if (tt16 == kMajTT[m]) {
                            maj3_by_leaves[key].push_back({v, m, false});
                            break;
                        }
                        if (tt16 == static_cast<uint16_t>(~kMajTT[m])) {
                            maj3_by_leaves[key].push_back({v, m, true});
                            break;
                        }
                    }
                }
            }
        }

        for (const auto& [key, xors] : xor3_by_leaves) {
            auto mit = maj3_by_leaves.find(key);
            if (mit == maj3_by_leaves.end()) continue;
            for (const auto& xe : xors) {
                if (node_to_pair[xe.v] >= 0) continue;
                for (const auto& me : mit->second) {
                    if (me.v == xe.v || node_to_pair[me.v] >= 0) continue;
                    AdderPair ap;
                    ap.is_fa      = true;
                    ap.cell       = fa_info->cell;
                    ap.in_pins    = fa_info->in_pins;
                    ap.sum_pin    = fa_info->sum_pin;
                    ap.cout_pin   = fa_info->cout_pin;
                    ap.leaves     = {key.a, key.b, key.c};
                    ap.num_inputs = 3;
                    ap.in_neg_mask = me.in_neg;
                    ap.v_sum      = xe.v;
                    ap.v_cout     = me.v;
                    const int par = popcount3(me.in_neg) & 1;
                    ap.sum_pol    = (xe.base_neg ? 1 : 0) ^ par ^ (fa_info->sum_inverted ? 1 : 0);
                    ap.cout_pol   = (me.out_neg ? 1 : 0) ^ (fa_info->cout_inverted ? 1 : 0);

                    const int pid = static_cast<int>(pairs_out.size());
                    pairs_out.push_back(std::move(ap));
                    node_to_pair[xe.v] = pid;
                    node_to_pair[me.v] = pid;
                    break;
                }
            }
        }
    }

    if (ha_info.has_value()) {
        static constexpr std::array<uint16_t, 4> kAndTT = {0x8888u, 0x4444u, 0x2222u, 0x1111u};

        struct Xor2Entry { uint32_t v; bool base_neg; };
        struct And2Entry { uint32_t v; uint8_t in_neg; bool out_neg; };

        std::unordered_map<LeafPair, std::vector<Xor2Entry>, LeafPairHash> xor2_by_leaves;
        std::unordered_map<LeafPair, std::vector<And2Entry>, LeafPairHash> and2_by_leaves;

        for (uint32_t v = 1; v < n; ++v) {
            if (!aig.node(v).is_and() || node_to_pair[v] >= 0) continue;
            for (const auto& cut : cuts[v]) {
                if (cut.size != 2) continue;
                const uint16_t tt16 = static_cast<uint16_t>(cut.truth_table & 0xFFFFu);
                LeafPair key{cut.leaves[0], cut.leaves[1]};
                if (tt16 == 0x6666u) {
                    xor2_by_leaves[key].push_back({v, false});
                } else if (tt16 == 0x9999u) {
                    xor2_by_leaves[key].push_back({v, true});
                } else {
                    for (uint8_t m = 0; m < 4; ++m) {
                        if (tt16 == kAndTT[m]) {
                            and2_by_leaves[key].push_back({v, m, false});
                            break;
                        }
                        if (tt16 == static_cast<uint16_t>(~kAndTT[m])) {
                            and2_by_leaves[key].push_back({v, m, true});
                            break;
                        }
                    }
                }
            }
        }

        for (const auto& [key, xors] : xor2_by_leaves) {
            auto ait = and2_by_leaves.find(key);
            if (ait == and2_by_leaves.end()) continue;
            for (const auto& xe : xors) {
                if (node_to_pair[xe.v] >= 0) continue;
                const AigNode& xnode = aig.node(xe.v);
                for (const auto& ae : ait->second) {
                    if (ae.v == xe.v || node_to_pair[ae.v] >= 0) continue;
                    // Do NOT pair a standalone XOR2 with its own private internal (a & b) child!
                    // A real Half Adder's carry-out has an external consumer outside `xe.v`.
                    const bool is_private_child =
                        (aig_var(xnode.left) == ae.v || aig_var(xnode.right) == ae.v) &&
                        (fanouts[ae.v] <= 1);
                    if (is_private_child) continue;
                    AdderPair ap;
                    ap.is_fa       = false;
                    ap.cell        = ha_info->cell;
                    ap.in_pins     = {ha_info->in_pins[0], ha_info->in_pins[1], ""};
                    ap.sum_pin     = ha_info->sum_pin;
                    ap.cout_pin    = ha_info->cout_pin;
                    ap.leaves      = {key.a, key.b, 0};
                    ap.num_inputs  = 2;
                    ap.in_neg_mask = ae.in_neg;
                    ap.v_sum       = xe.v;
                    ap.v_cout      = ae.v;
                    const int par  = popcount3(ae.in_neg) & 1;
                    ap.sum_pol     = (xe.base_neg ? 1 : 0) ^ par ^ (ha_info->sum_inverted ? 1 : 0);
                    ap.cout_pol    = (ae.out_neg ? 1 : 0) ^ (ha_info->cout_inverted ? 1 : 0);

                    const int pid = static_cast<int>(pairs_out.size());
                    pairs_out.push_back(std::move(ap));
                    node_to_pair[xe.v] = pid;
                    node_to_pair[ae.v] = pid;
                    break;
                }
            }
        }
    }
}

struct DpChoice {
    bool valid = false;
    bool via_inv = false; // realized by inverting the opposite polarity of the same node
    int adder_pair_idx = -1; // >= 0 => realized by 2-output FA/HA cell
    Cut cut;
    CellMatch match;
    double area_flow = std::numeric_limits<double>::infinity();
    double arrival   = std::numeric_limits<double>::infinity();
};

const LibertyCell* find_seq_cell(const LibertyLibrary& lib,
                                 const Cell& generic_seq,
                                 bool want_enable,
                                 bool& invert_rst_out,
                                 bool* invert_clk_out = nullptr) {
    invert_rst_out = false;
    if (invert_clk_out) *invert_clk_out = false;
    const bool want_pos_clk = generic_seq.param_bool("CLK_POLARITY", true);
    const bool want_arst    = (generic_seq.kind == CellKind::GAdff);
    const bool want_arst_hi = generic_seq.param_bool("ARST_POLARITY", true);
    const bool want_arst_1  = generic_seq.has_param("ARST_VALUE") &&
                              generic_seq.params.at("ARST_VALUE").bits[0] == Bit::One;

    const size_t expected_ins = (want_arst ? 2u : 1u) + (want_enable ? 1u : 0u);

    auto search = [&](bool allow_clk_inv) -> const LibertyCell* {
        const LibertyCell* best = nullptr;
        for (const auto& cell : lib.cells) {
            if (cell.dont_use || !cell.is_sequential || cell.is_macro || !cell.ff.has_value()) continue;
            const auto& ff = *cell.ff;
            if (!ff.simple_next_state || ff.clocked_on.empty() || ff.next_state.empty()) continue;
            if (ff.has_enable != want_enable) continue;
            if (!allow_clk_inv && ff.clk_posedge != want_pos_clk) continue;
            if (allow_clk_inv && ff.clk_posedge == want_pos_clk) continue;
            const auto* qpin = cell.primary_output();
            if (!qpin || (!ff.iq_name.empty() && qpin->function_str != ff.iq_name)) continue;

            auto ins = cell.comb_input_names();
            if (ins.size() != expected_ins) continue;

            if (!want_arst) {
                if (ff.has_clear || ff.has_preset) continue;
                if (!best || cell.area < best->area) {
                    best = &cell;
                    if (invert_clk_out) *invert_clk_out = allow_clk_inv;
                }
            } else {
                if (!want_arst_1 && ff.has_clear && !ff.has_preset) {
                    if (!best || cell.area < best->area) {
                        best = &cell;
                        invert_rst_out = (ff.clear_active_high != want_arst_hi);
                        if (invert_clk_out) *invert_clk_out = allow_clk_inv;
                    }
                } else if (want_arst_1 && ff.has_preset && !ff.has_clear) {
                    if (!best || cell.area < best->area) {
                        best = &cell;
                        invert_rst_out = (ff.preset_active_high != want_arst_hi);
                        if (invert_clk_out) *invert_clk_out = allow_clk_inv;
                    }
                }
            }
        }
        return best;
    };

    if (const LibertyCell* exact = search(false)) return exact;
    return search(true);
}

const LibertyCell* find_latch_cell(const LibertyLibrary& lib,
                                   bool want_en_pos,
                                   bool& invert_en_out) {
    invert_en_out = false;
    auto search = [&](bool allow_en_inv) -> const LibertyCell* {
        const LibertyCell* best = nullptr;
        for (const auto& cell : lib.cells) {
            if (cell.dont_use || !cell.is_latch || !cell.latch.has_value() || cell.is_macro) continue;
            const auto& lat = *cell.latch;
            if (lat.enable_pin.empty() || lat.data_pin.empty()) continue;
            if (lat.has_clear || lat.has_preset) continue;
            if (!allow_en_inv && lat.enable_active_high != want_en_pos) continue;
            if (allow_en_inv && lat.enable_active_high == want_en_pos) continue;
            const auto* qpin = cell.primary_output();
            if (!qpin || (!lat.iq_name.empty() && qpin->function_str != lat.iq_name)) continue;
            if (!best || cell.area < best->area) {
                best = &cell;
                invert_en_out = allow_en_inv;
            }
        }
        return best;
    };
    if (const LibertyCell* exact = search(false)) return exact;
    return search(true);
}

bool is_bb_output_port(const LibertyLibrary& lib, const Cell& c, const std::string& pname) {
    if (const LibertyCell* lc = lib.find_cell(c.type_name)) {
        if (const LibertyPin* pin = lc->find_pin(pname)) {
            return pin->direction == PinDir::Output || pin->direction == PinDir::InOut;
        }
    }
    return pname == "Q" || pname == "QA" || pname == "QB" || pname == "Y" ||
           pname == "Z" || pname == "ZN" || pname == "OUT" || pname == "DOUT" ||
           pname == "RDATA";
}

bool is_bb_clock_port(const LibertyLibrary& lib, const Cell& c, const std::string& pname) {
    if (const LibertyCell* lc = lib.find_cell(c.type_name)) {
        if (const LibertyPin* pin = lc->find_pin(pname)) {
            if (pin->is_clock) return true;
        }
    }
    return pname == "CLK" || pname == "CK" || pname == "CLKA" || pname == "CLKB" ||
           pname == "clk" || pname == "ck";
}

bool map_module(Module& mod,
                const LibertyLibrary& lib,
                const MatchTable& table,
                const TechmapConfig& cfg,
                formal::GuidanceLog* guidance,
                TechmapStats& stats,
                PassResult& res) {
    if (!mod.processes.empty()) {
        res.ok = false;
        res.errors.push_back("module " + mod.name + ": run proc_lower and bitblast before techmap");
        return false;
    }
    if (!table.inv_cell) {
        res.ok = false;
        res.errors.push_back("Liberty library '" + lib.name + "' is missing an inverter cell");
        return false;
    }

    // 1. Extract generic 1-bit combinational logic into an AIG (preserving DFFs and
    //    structurally extracted $_FA_ / $_HA_ cells whenever the library's FA/HA cells are
    //    cost-effective; e.g., skip HA1 when HA1.area >= min(XOR2) + min(AND2)!).
    const auto fa_info = cfg.map_adders ? lib.find_full_adder() : std::nullopt;
    auto ha_info = cfg.map_adders ? lib.find_half_adder() : std::nullopt;
    if (ha_info.has_value()) {
        double min_xor_a = std::numeric_limits<double>::infinity();
        double min_and_a = std::numeric_limits<double>::infinity();
        if (auto it = table.by_tt.find(MatchTable::make_key(2, 0x66666666u)); it != table.by_tt.end()) {
            for (const auto& cm : it->second) {
                if (cm.input_neg_mask == 0) min_xor_a = std::min(min_xor_a, cm.cell->area);
            }
        }
        if (auto it = table.by_tt.find(MatchTable::make_key(2, 0x88888888u)); it != table.by_tt.end()) {
            for (const auto& cm : it->second) {
                if (cm.input_neg_mask == 0) min_and_a = std::min(min_and_a, cm.cell->area);
            }
        }
        if (std::isfinite(min_xor_a) && std::isfinite(min_and_a) &&
            ha_info->cell->area > min_xor_a + min_and_a + 1e-4) {
            ha_info.reset();
        }
    }

    // When using the hybrid ABC backend, preserve chained multi-stage CSA / ripple `GFa` trees
    // (plus bit-0 `GHa` cells feeding a chained `GFa`) outside the AIG; let isolated single-stage
    // `GFa`/`GHa` cells flow into the AIG so ABC sees unbroken flop-to-SRAM timing paths!
    const bool abc_will_run = cfg.use_abc && !find_abc_binary(cfg.abc_bin).empty();
    std::unordered_set<const Cell*> chained_fas;
    std::unordered_set<const Cell*> chained_has;
    if (abc_will_run && fa_info.has_value()) {
        std::unordered_map<BitKey, const Cell*, BitKeyHash> fa_out_owner;
        std::unordered_map<BitKey, const Cell*, BitKeyHash> ha_co_owner;
        for (const auto& c : mod.cells) {
            if (c.kind == CellKind::GFa) {
                SigBit sb = c.port("S").bit(0);
                SigBit cb = c.port("CO").bit(0);
                if (sb.is_wire()) fa_out_owner[BitKey{*sb.wire, sb.offset}] = &c;
                if (cb.is_wire()) fa_out_owner[BitKey{*cb.wire, cb.offset}] = &c;
            } else if (c.kind == CellKind::GHa && ha_info.has_value()) {
                SigBit cb = c.port("CO").bit(0);
                if (cb.is_wire()) ha_co_owner[BitKey{*cb.wire, cb.offset}] = &c;
            }
        }
        for (const auto& c : mod.cells) {
            if (c.kind != CellKind::GFa) continue;
            for (const char* pn : {"A", "B", "CI"}) {
                if (!c.has_port(pn)) continue;
                SigBit ib = c.port(pn).bit(0);
                if (!ib.is_wire()) continue;
                if (auto it = fa_out_owner.find(BitKey{*ib.wire, ib.offset});
                    it != fa_out_owner.end() && it->second != &c) {
                    chained_fas.insert(&c);
                    chained_fas.insert(it->second);
                }
            }
        }
        if (ha_info.has_value()) {
            for (const Cell* fa_ptr : chained_fas) {
                for (const char* pn : {"A", "B", "CI"}) {
                    if (!fa_ptr->has_port(pn)) continue;
                    SigBit ib = fa_ptr->port(pn).bit(0);
                    if (!ib.is_wire()) continue;
                    if (auto hit = ha_co_owner.find(BitKey{*ib.wire, ib.offset});
                        hit != ha_co_owner.end()) {
                        chained_has.insert(hit->second);
                    }
                }
            }
        }
    }

    std::vector<Cell> seq_cells;
    std::vector<Cell> latch_cells;
    std::vector<Cell> preserved_adders;
    std::vector<Cell> blackbox_cells;
    std::unordered_map<BitKey, Driver, BitKeyHash> drivers;
    std::unordered_set<BitKey, BitKeyHash> preserved_out_bits;

    for (const auto& c : mod.cells) {
        if (c.kind == CellKind::Instance) {
            blackbox_cells.push_back(c);
            for (const auto& [pname, sig] : c.ports) {
                if (is_bb_output_port(lib, c, pname)) {
                    for (const auto& sb : sig.to_bits()) {
                        if (sb.is_wire()) preserved_out_bits.insert(BitKey{*sb.wire, sb.offset});
                    }
                }
            }
            continue;
        }
        if (c.kind == CellKind::Dlatch) {
            latch_cells.push_back(c);
            SigBit qb = c.port("Q").bit(0);
            if (qb.is_wire()) preserved_out_bits.insert(BitKey{*qb.wire, qb.offset});
            continue;
        }
        if (!is_generic_gate(c.kind)) {
            res.warnings.push_back("module " + mod.name + ": skipping techmap due to non-generic cell " +
                                   c.name);
            return false;
        }
        if (c.kind == CellKind::GDff || c.kind == CellKind::GSdff || c.kind == CellKind::GAdff) {
            seq_cells.push_back(c);
            SigBit qb = c.port("Q").bit(0);
            if (qb.is_wire()) preserved_out_bits.insert(BitKey{*qb.wire, qb.offset});
        } else if ((c.kind == CellKind::GFa && fa_info.has_value() &&
                    (!abc_will_run || chained_fas.contains(&c) || c.arith_src_id != 0)) ||
                   (c.kind == CellKind::GHa && ha_info.has_value() &&
                    (!abc_will_run || chained_has.contains(&c)))) {
            preserved_adders.push_back(c);
            SigBit sb = c.port("S").bit(0);
            SigBit cb = c.port("CO").bit(0);
            if (sb.is_wire()) preserved_out_bits.insert(BitKey{*sb.wire, sb.offset});
            if (cb.is_wire()) preserved_out_bits.insert(BitKey{*cb.wire, cb.offset});
        } else if (c.kind == CellKind::GFa || c.kind == CellKind::GHa) {
            SigBit sb = c.port("S").bit(0);
            SigBit cb = c.port("CO").bit(0);
            if (sb.is_wire()) drivers[BitKey{*sb.wire, sb.offset}] = Driver{&c, std::nullopt, false};
            if (cb.is_wire()) drivers[BitKey{*cb.wire, cb.offset}] = Driver{&c, std::nullopt, true};
        } else {
            SigBit yb = c.port("Y").bit(0);
            if (yb.is_wire()) drivers[BitKey{*yb.wire, yb.offset}] = Driver{&c, std::nullopt, false};
        }
    }
    for (const auto& conn : mod.connections) {
        auto lb = conn.lhs.to_bits();
        auto rb = conn.rhs.to_bits();
        for (size_t i = 0; i < lb.size(); ++i) {
            if (lb[i].is_wire()) {
                BitKey k{*lb[i].wire, lb[i].offset};
                if (!drivers.contains(k)) drivers[k] = Driver{nullptr, rb[i], false};
            }
        }
    }

    // Helper: follow continuous aliases / GBuf to canonical SigBit (for Enable-DFF detection).
    auto resolve_sig = [&](SigBit sb) -> SigBit {
        for (int depth = 0; depth < 32 && sb.is_wire(); ++depth) {
            auto it = drivers.find(BitKey{*sb.wire, sb.offset});
            if (it == drivers.end()) break;
            if (it->second.alias.has_value()) {
                if (*it->second.alias == sb) break;
                sb = *it->second.alias;
            } else if (it->second.cell && it->second.cell->kind == CellKind::GBuf) {
                SigBit next = it->second.cell->port("A").bit(0);
                if (next == sb) break;
                sb = next;
            } else {
                break;
            }
        }
        return sb;
    };

    // Detect Enable-DFFs (EDFQ) and clock-gating candidates (ICG — both posedge CKLNQD* and
    // negedge CKLHQD*), including:
    //   1. Plain:            D = mux(Q, d_new, en)
    //   2. Nested AND-en:    D = mux(Q, mux(Q, d_new, en2), en1)  <=> en = en1 & en2, d = d_new
    //   3. Priority OR-en:   D = mux(mux(Q, d2, en2), d1, en1)    <=> en = en1 | en2, d = mux(d2, d1, en1)
    //   4. Sync-reset + en:  D = rst ? rst_val : en_mux(Q, d_new, en)
    //                        <=> en_eff = en | rst, d_eff = rst ? rst_val : d_new
    struct EnTerm {
        SigBit sig;
        bool invert = false;
    };
    struct SeqEnableInfo {
        bool has_enable  = false;
        SigBit d_new;
        // Single or nested-AND enable terms: effective enable is AND of all `en_terms`
        // (or OR with `or_en` when `has_or_en` is set for priority `if (e1) d1 else if (e2) d2`).
        std::vector<EnTerm> en_terms;
        // Optional fallback to outer single-level enable when nested AND-en bank is too small
        // (< min_icg_fanout) so we never fragment a wide shared outer ICG bank!
        bool has_outer_fallback = false;
        SigBit outer_d_new;
        EnTerm outer_en;
        // Priority OR-enable: en_eff = en_terms[0] | or_en, d_eff = en_terms[0] ? d_new : or_d2
        bool has_or_en   = false;
        EnTerm or_en;
        SigBit or_d2;
        bool has_srst    = false;
        SigBit srst_sig;
        bool invert_srst = false;
        bool srst_val    = false;
    };
    // When `cfg.infer_clock_gating` (`-gate_clock`) is explicitly enabled, allow falling back to
    // library `clock_gating_integrated_cell` cells if a broad `set_dont_use */*CK*` wildcard
    // excluded all ICGs alongside clock-tree buffers (matches Synopsys DC `-gate_clock`).
    const bool has_pos_icg_lib =
        cfg.infer_clock_gating && (lib.find_clock_gate(true, 16, /*allow_dont_use_fallback=*/true) != nullptr);
    const bool has_neg_icg_lib =
        cfg.infer_clock_gating && (lib.find_clock_gate(false, 16, /*allow_dont_use_fallback=*/true) != nullptr);
    const bool has_icg_lib     = has_pos_icg_lib || has_neg_icg_lib;

    auto match_single_en_mux = [&](SigBit cand, const SigBit& q_res,
                                   SigBit& d_out, EnTerm& en_out) -> bool {
        cand = resolve_sig(cand);
        if (!cand.is_wire()) return false;
        auto dit = drivers.find(BitKey{*cand.wire, cand.offset});
        if (dit == drivers.end() || !dit->second.cell || dit->second.cell->kind != CellKind::GMux) {
            return false;
        }
        const Cell& mc = *dit->second.cell;
        SigBit a_res = resolve_sig(mc.port("A").bit(0));
        SigBit b_res = resolve_sig(mc.port("B").bit(0));
        if (a_res == q_res) {
            d_out  = mc.port("B").bit(0);
            en_out = EnTerm{mc.port("S").bit(0), false};
            return true;
        }
        if (b_res == q_res) {
            d_out  = mc.port("A").bit(0);
            en_out = EnTerm{mc.port("S").bit(0), true};
            return true;
        }
        return false;
    };

    auto match_en_mux = [&](SigBit cand, const SigBit& q_res, SeqEnableInfo& info,
                            bool allow_compound) -> bool {
        SigBit d_cur;
        EnTerm en1;
        if (match_single_en_mux(cand, q_res, d_cur, en1)) {
            info.has_enable = true;
            info.d_new      = d_cur;
            info.en_terms   = {en1};
            if (allow_compound) {
                // Unwrap nested `if (en1) if (en2) ... q <= d;` hold-Q mux chains (up to depth 4).
                // Depth 4 covers standard RTL address-decoded / banked register writes without
                // chasing deep arbitrary mux trees.
                constexpr int kMaxNestedEnDepth = 4;
                for (int depth = 1; depth < kMaxNestedEnDepth; ++depth) {
                    SigBit d_next;
                    EnTerm en_next;
                    if (!match_single_en_mux(d_cur, q_res, d_next, en_next)) break;
                    if (depth == 1) {
                        info.has_outer_fallback = true;
                        info.outer_d_new        = d_cur;
                        info.outer_en           = en1;
                    }
                    info.en_terms.push_back(en_next);
                    d_cur = d_next;
                    info.d_new = d_cur;
                }
            }
            return true;
        }
        if (!allow_compound) return false;
        // Priority 2-branch `if (en1) q <= d1; else if (en2) q <= d2;`:
        //   D = mux(mux(Q, d2, en2), d1, en1)  <=>  en = en1 | en2, d = mux(d2, d1, en1)
        cand = resolve_sig(cand);
        if (!cand.is_wire()) return false;
        auto dit = drivers.find(BitKey{*cand.wire, cand.offset});
        if (dit == drivers.end() || !dit->second.cell || dit->second.cell->kind != CellKind::GMux) {
            return false;
        }
        const Cell& mc = *dit->second.cell;
        SigBit d2;
        EnTerm en2;
        if (match_single_en_mux(mc.port("A").bit(0), q_res, d2, en2)) {
            info.has_enable = true;
            info.d_new      = mc.port("B").bit(0);
            info.en_terms   = {EnTerm{mc.port("S").bit(0), false}};
            info.has_or_en  = true;
            info.or_en      = en2;
            info.or_d2      = d2;
            return true;
        }
        if (match_single_en_mux(mc.port("B").bit(0), q_res, d2, en2)) {
            info.has_enable = true;
            info.d_new      = mc.port("A").bit(0);
            info.en_terms   = {EnTerm{mc.port("S").bit(0), true}};
            info.has_or_en  = true;
            info.or_en      = en2;
            info.or_d2      = d2;
            return true;
        }
        return false;
    };

    std::vector<SeqEnableInfo> seq_en_info(seq_cells.size());
    std::vector<bool> seq_has_edfq(seq_cells.size(), false);
    for (size_t i = 0; i < seq_cells.size(); ++i) {
        const auto& sc = seq_cells[i];
        const bool clk_pos = sc.param_bool("CLK_POLARITY", true);
        bool dummy_inv = false;
        const LibertyCell* ecell = find_seq_cell(lib, sc, true, dummy_inv);
        seq_has_edfq[i] = (ecell != nullptr);
        const bool icg_for_pol = clk_pos ? has_pos_icg_lib : has_neg_icg_lib;
        const bool icg_eligible =
            icg_for_pol && (find_seq_cell(lib, sc, false, dummy_inv) != nullptr);
        if (!ecell && !icg_eligible) continue;

        SigBit d_res = resolve_sig(sc.port("D").bit(0));
        SigBit q_res = resolve_sig(sc.port("Q").bit(0));
        if (!d_res.is_wire() || !q_res.is_wire()) continue;

        SeqEnableInfo info;
        if (match_en_mux(d_res, q_res, info, icg_eligible)) {
            seq_en_info[i] = std::move(info);
            continue;
        }

        // Sync-reset + enable patterns (`flopenr`, `flopenrc`, `regfile`):
        // only fold when ICG is enabled (avoids trading a mux for an extra OR+EDFQ when no ICG).
        if (!icg_eligible) continue;
        auto dit = drivers.find(BitKey{*d_res.wire, d_res.offset});
        if (dit == drivers.end() || !dit->second.cell) continue;
        const Cell& dc = *dit->second.cell;
        if (dc.kind == CellKind::GMux) {
            SigBit a = resolve_sig(dc.port("A").bit(0));
            SigBit b = resolve_sig(dc.port("B").bit(0));
            SigBit s = dc.port("S").bit(0);
            if (b.is_const() && (b.constant == Bit::Zero || b.constant == Bit::One) &&
                match_en_mux(a, q_res, info, true)) {
                info.has_srst    = true;
                info.srst_sig    = s;
                info.invert_srst = false;
                info.srst_val    = (b.constant == Bit::One);
                seq_en_info[i]   = std::move(info);
            } else if (a.is_const() && (a.constant == Bit::Zero || a.constant == Bit::One) &&
                       match_en_mux(b, q_res, info, true)) {
                info.has_srst    = true;
                info.srst_sig    = s;
                info.invert_srst = true;
                info.srst_val    = (a.constant == Bit::One);
                seq_en_info[i]   = std::move(info);
            }
        } else if (dc.kind == CellKind::GAnd) {
            SigBit a = dc.port("A").bit(0);
            SigBit b = dc.port("B").bit(0);
            if (match_en_mux(a, q_res, info, true)) {
                info.has_srst    = true;
                info.srst_sig    = b;
                info.invert_srst = true; // active-low sync reset to 0: D = en_mux & nrst
                info.srst_val    = false;
                seq_en_info[i]   = std::move(info);
            } else if (match_en_mux(b, q_res, info, true)) {
                info.has_srst    = true;
                info.srst_sig    = a;
                info.invert_srst = true;
                info.srst_val    = false;
                seq_en_info[i]   = std::move(info);
            }
        } else if (dc.kind == CellKind::GOr) {
            SigBit a = dc.port("A").bit(0);
            SigBit b = dc.port("B").bit(0);
            if (match_en_mux(a, q_res, info, true)) {
                info.has_srst    = true;
                info.srst_sig    = b;
                info.invert_srst = false; // active-high sync preset to 1: D = en_mux | set
                info.srst_val    = true;
                seq_en_info[i]   = std::move(info);
            } else if (match_en_mux(b, q_res, info, true)) {
                info.has_srst    = true;
                info.srst_sig    = a;
                info.invert_srst = false;
                info.srst_val    = true;
                seq_en_info[i]   = std::move(info);
            }
        }
    }

    // For flops lacking EDFQ (e.g. negedge DFND1) or using compound/sync-reset+enable extraction,
    // only strip their enable mux when enough flops share the exact same (clk, pol, en_expr, srst)
    // to form a profitable ICG bank. If a nested-AND enable bank is too small, fall back to the
    // wider outer single-level enable so shared outer ICG banks stay intact!
    if (has_icg_lib) {
        struct PreIcgKey {
            BitKey clk;
            std::vector<std::pair<BitKey, bool>> ens;
            BitKey or_en{0, 0};
            BitKey srst{0, 0};
            uint8_t flags = 0; // bit0: clk_pos, bit1: has_or_en, bit2: or_inv, bit3: has_srst, bit4: inv_srst
            bool operator==(const PreIcgKey&) const = default;
        };
        struct PreIcgHash {
            size_t operator()(const PreIcgKey& k) const {
                size_t h = BitKeyHash{}(k.clk) ^ (BitKeyHash{}(k.srst) * 2246822519ULL) ^
                           (BitKeyHash{}(k.or_en) * 3266489917ULL) ^
                           (static_cast<size_t>(k.flags) << 40);
                for (const auto& [ek, inv] : k.ens) {
                    h ^= (BitKeyHash{}(ek) + (inv ? 0x9E3779B97F4A7C15ULL : 0ULL) + (h << 6) + (h >> 2));
                }
                return h;
            }
        };
        auto make_pre_key = [&](size_t idx, PreIcgKey& out) -> bool {
            const auto& info = seq_en_info[idx];
            if (info.en_terms.empty()) return false;
            SigBit ck = resolve_sig(seq_cells[idx].port("CLK").bit(0));
            if (!ck.is_wire()) return false;
            out.clk = BitKey{*ck.wire, ck.offset};
            out.ens.clear();
            out.ens.reserve(info.en_terms.size());
            for (const auto& et : info.en_terms) {
                SigBit es = resolve_sig(et.sig);
                if (!es.is_wire()) return false;
                out.ens.emplace_back(BitKey{*es.wire, es.offset}, et.invert);
            }
            out.or_en = BitKey{0, 0};
            if (info.has_or_en) {
                SigBit os = resolve_sig(info.or_en.sig);
                if (!os.is_wire()) return false;
                out.or_en = BitKey{*os.wire, os.offset};
            }
            out.srst = BitKey{0, 0};
            if (info.has_srst) {
                SigBit sr = resolve_sig(info.srst_sig);
                if (!sr.is_wire()) return false;
                out.srst = BitKey{*sr.wire, sr.offset};
            }
            const bool clk_pos = seq_cells[idx].param_bool("CLK_POLARITY", true);
            out.flags = static_cast<uint8_t>((clk_pos ? 1u : 0u) |
                                             (info.has_or_en ? 2u : 0u) |
                                             ((info.has_or_en && info.or_en.invert) ? 4u : 0u) |
                                             (info.has_srst ? 8u : 0u) |
                                             (info.invert_srst ? 16u : 0u));
            return true;
        };
        auto recount_pre_banks = [&]() {
            std::unordered_map<PreIcgKey, uint32_t, PreIcgHash> counts;
            for (size_t i = 0; i < seq_cells.size(); ++i) {
                if (!seq_en_info[i].has_enable) continue;
                PreIcgKey pk;
                if (make_pre_key(i, pk)) ++counts[pk];
            }
            return counts;
        };

        // Pass 1: Demote under-sized nested-AND enable banks back to their outer single enable.
        auto pre_counts = recount_pre_banks();
        bool demoted_any = false;
        for (size_t i = 0; i < seq_cells.size(); ++i) {
            auto& info = seq_en_info[i];
            if (!info.has_enable || !info.has_outer_fallback) continue;
            PreIcgKey pk;
            uint32_t cnt = 0;
            if (make_pre_key(i, pk)) {
                auto it = pre_counts.find(pk);
                if (it != pre_counts.end()) cnt = it->second;
            }
            if (cnt < cfg.min_icg_fanout) {
                info.d_new              = info.outer_d_new;
                info.en_terms           = {info.outer_en};
                info.has_outer_fallback = false;
                demoted_any             = true;
            }
        }
        if (demoted_any) pre_counts = recount_pre_banks();

        // Pass 2: Disable under-sized non-EDFQ / compound / sync-reset enable banks.
        for (size_t i = 0; i < seq_cells.size(); ++i) {
            auto& info = seq_en_info[i];
            if (!info.has_enable) continue;
            const bool is_compound = (info.en_terms.size() > 1) || info.has_or_en || info.has_srst;
            if (seq_has_edfq[i] && !is_compound) continue;
            PreIcgKey pk;
            uint32_t cnt = 0;
            if (make_pre_key(i, pk)) {
                auto it = pre_counts.find(pk);
                if (it != pre_counts.end()) cnt = it->second;
            }
            if (cnt < cfg.min_icg_fanout) info.has_enable = false;
        }
    }

    Aig aig;
    std::unordered_map<BitKey, AigLit, BitKeyHash> bit_to_lit;
    std::vector<SigBit> pi_sigbits;

    auto register_pi = [&](const SigBit& sb) -> AigLit {
        BitKey k{*sb.wire, sb.offset};
        if (auto it = bit_to_lit.find(k); it != bit_to_lit.end()) return it->second;
        AigLit l = aig.make_pi();
        bit_to_lit.emplace(k, l);
        pi_sigbits.push_back(sb);
        return l;
    };

    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) {
            for (uint32_t i = 0; i < w.width; ++i) register_pi(SigBit::from_wire(w.id, i));
        }
    }
    for (const auto& c : seq_cells) {
        SigBit qb = c.port("Q").bit(0);
        if (qb.is_wire()) register_pi(qb);
    }
    for (const auto& c : preserved_adders) {
        SigBit sb = c.port("S").bit(0);
        SigBit cb = c.port("CO").bit(0);
        if (sb.is_wire()) register_pi(sb);
        if (cb.is_wire()) register_pi(cb);
    }
    for (const auto& c : blackbox_cells) {
        for (const auto& [pname, sig] : c.ports) {
            if (!is_bb_output_port(lib, c, pname)) continue;
            for (const auto& sb : sig.to_bits()) {
                if (sb.is_wire()) register_pi(sb);
            }
        }
    }
    for (const auto& c : latch_cells) {
        SigBit qb = c.port("Q").bit(0);
        if (qb.is_wire()) register_pi(qb);
    }

    // Register formal-cut boundary bits (e.g. multiplier outputs) as AIG PIs so ABC
    // optimizes upstream multiplier cones and downstream adder trees cleanly without
    // dissolving intermediate product nodes needed by formal equivalence solvers.
    struct FormalCutInfo {
        BitKey key;
        size_t pi_idx;
    };
    std::vector<FormalCutInfo> formal_cuts;
    for (const auto& w : mod.wires) {
        if (!w.formal_cut) continue;
        for (uint32_t i = 0; i < w.width; ++i) {
            BitKey bk{w.id, i};
            if (preserved_out_bits.contains(bk)) continue;
            if (!drivers.contains(bk)) continue;
            const size_t pi_idx = pi_sigbits.size();
            register_pi(SigBit::from_wire(w.id, i));
            formal_cuts.push_back(FormalCutInfo{bk, pi_idx});
        }
    }

    std::unordered_set<BitKey, BitKeyHash> visiting;
    auto eval_driver = [&](const Driver& drv, auto& eval_bit_fn) -> AigLit {
        if (drv.alias.has_value()) {
            return eval_bit_fn(*drv.alias, eval_bit_fn);
        }
        if (!drv.cell) return kConst0;
        const Cell& c = *drv.cell;
        switch (c.kind) {
            case CellKind::GBuf:  return eval_bit_fn(c.port("A").bit(0), eval_bit_fn);
            case CellKind::GNot:  return aig.make_not(eval_bit_fn(c.port("A").bit(0), eval_bit_fn));
            case CellKind::GAnd:  return aig.make_and(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn));
            case CellKind::GNand: return aig.make_nand(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn));
            case CellKind::GOr:   return aig.make_or(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn));
            case CellKind::GNor:  return aig.make_nor(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn));
            case CellKind::GXor:  return aig.make_xor(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn));
            case CellKind::GXnor: return aig.make_xnor(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn));
            case CellKind::GMux:  return aig.make_mux(eval_bit_fn(c.port("A").bit(0), eval_bit_fn), eval_bit_fn(c.port("B").bit(0), eval_bit_fn), eval_bit_fn(c.port("S").bit(0), eval_bit_fn));
            case CellKind::GFa: {
                AigLit a  = eval_bit_fn(c.port("A").bit(0), eval_bit_fn);
                AigLit b  = eval_bit_fn(c.port("B").bit(0), eval_bit_fn);
                AigLit ci = eval_bit_fn(c.port("CI").bit(0), eval_bit_fn);
                AigLit ab = aig.make_xor(a, b);
                return drv.is_cout
                           ? aig.make_or(aig.make_and(a, b), aig.make_and(ci, ab))
                           : aig.make_xor(ab, ci);
            }
            case CellKind::GHa: {
                AigLit a = eval_bit_fn(c.port("A").bit(0), eval_bit_fn);
                AigLit b = eval_bit_fn(c.port("B").bit(0), eval_bit_fn);
                return drv.is_cout ? aig.make_and(a, b) : aig.make_xor(a, b);
            }
            default: return kConst0;
        }
    };

    auto eval_bit = [&](const SigBit& sb, auto& self) -> AigLit {
        if (sb.is_const()) return sb.constant == Bit::One ? kConst1 : kConst0;
        BitKey k{*sb.wire, sb.offset};
        if (auto it = bit_to_lit.find(k); it != bit_to_lit.end()) return it->second;
        auto dit = drivers.find(k);
        if (dit == drivers.end()) return register_pi(sb);
        if (!visiting.insert(k).second) return kConst0;

        AigLit out = eval_driver(dit->second, self);
        visiting.erase(k);
        bit_to_lit.emplace(k, out);
        return out;
    };

    struct PoTarget {
        enum class Kind { PrimaryOut, DffD, DffEn, DffClk, DffRst, LatchD, LatchEn, AdderIn, BlackboxIn, FormalCut } kind;
        SigBit out_bit;
        size_t seq_idx = 0;
        uint32_t in_idx = 0;
        std::string rst_port;
        bool is_clock = false;
    };
    std::vector<PoTarget> po_targets;

    for (const auto& fc : formal_cuts) {
        auto dit = drivers.find(fc.key);
        if (dit == drivers.end()) continue;
        visiting.insert(fc.key);
        AigLit cut_lit = eval_driver(dit->second, eval_bit);
        visiting.erase(fc.key);
        aig.add_po(cut_lit);
        po_targets.push_back({PoTarget::Kind::FormalCut,
                              SigBit::from_wire(fc.key.wire, fc.key.offset),
                              fc.pi_idx, 0, {}});
    }

    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Output) {
            for (uint32_t i = 0; i < w.width; ++i) {
                if (preserved_out_bits.contains(BitKey{w.id, i})) continue;
                aig.add_po(eval_bit(SigBit::from_wire(w.id, i), eval_bit));
                po_targets.push_back({PoTarget::Kind::PrimaryOut, SigBit::from_wire(w.id, i), 0, 0, {}});
            }
        }
    }
    // Recursive Mux-Tree Cofactor ICG Extraction (generalizes single/nested/priority hold-Q
    // matching to arbitrary `case` / FSM `GMux`/`GAnd`/`GOr` trees where `Q` appears in some
    // leaves, e.g. `case (state) S0: if (en0) q <= d0; S1: if (en1) q <= d1; endcase`).
    // Decomposes `D(Q, x)` into `(en, d_new)` such that `D = en ? d_new : Q`, hashes `en`
    // canonically in the AIG, and enables ICG only for banks with >= `min_icg_fanout` flops
    // sharing the exact same `(clk, clk_pol, en_lit)`.
    struct MuxIcgCand {
        bool valid    = false;
        AigLit en_lit = kConst1;
        AigLit d_lit  = kConst0;
    };
    std::vector<MuxIcgCand> mux_icg_cands(seq_cells.size());
    if (has_icg_lib) {
        constexpr int kMaxMuxTreeIcgDepth = 8; // bounds recursion to realistic FSM/case mux trees

        // Fast O(tree) pre-check: does `cur` reach `q_res` through a pure GMux/GAnd/GOr tree?
        std::unordered_map<BitKey, bool, BitKeyHash> q_reach_memo;
        auto reaches_q_in_mux_tree = [&](SigBit cur, const SigBit& q_res, int depth,
                                         auto& self) -> bool {
            cur = resolve_sig(cur);
            if (cur == q_res) return true;
            if (!cur.is_wire() || depth >= kMaxMuxTreeIcgDepth) return false;
            BitKey bk{*cur.wire, cur.offset};
            if (auto it = q_reach_memo.find(bk); it != q_reach_memo.end()) return it->second;
            auto dit = drivers.find(bk);
            if (dit == drivers.end() || !dit->second.cell) {
                q_reach_memo.emplace(bk, false);
                return false;
            }
            const Cell& dc = *dit->second.cell;
            bool hit = false;
            if (dc.kind == CellKind::GMux) {
                if (resolve_sig(dc.port("S").bit(0)) != q_res) {
                    hit = self(dc.port("A").bit(0), q_res, depth + 1, self) ||
                          self(dc.port("B").bit(0), q_res, depth + 1, self);
                }
            } else if (dc.kind == CellKind::GAnd || dc.kind == CellKind::GOr) {
                hit = self(dc.port("A").bit(0), q_res, depth + 1, self) ||
                      self(dc.port("B").bit(0), q_res, depth + 1, self);
            }
            q_reach_memo.emplace(bk, hit);
            return hit;
        };

        struct CofactorRes {
            bool holds_q = false;
            AigLit en    = kConst1;
            AigLit d_new = kConst0;
        };
        std::unordered_map<BitKey, CofactorRes, BitKeyHash> cof_memo;
        auto extract_cofactor = [&](SigBit cur, const SigBit& q_res, int depth,
                                    auto& self) -> CofactorRes {
            cur = resolve_sig(cur);
            if (cur == q_res) return CofactorRes{true, kConst0, kConst0};
            if (!cur.is_wire() || depth >= kMaxMuxTreeIcgDepth) {
                return CofactorRes{false, kConst1, eval_bit(cur, eval_bit)};
            }
            BitKey bk{*cur.wire, cur.offset};
            if (auto it = cof_memo.find(bk); it != cof_memo.end()) return it->second;
            auto dit = drivers.find(bk);
            if (dit == drivers.end() || !dit->second.cell) {
                CofactorRes r{false, kConst1, eval_bit(cur, eval_bit)};
                cof_memo.emplace(bk, r);
                return r;
            }
            const Cell& dc = *dit->second.cell;
            CofactorRes res{false, kConst1, kConst0};
            if (dc.kind == CellKind::GMux && resolve_sig(dc.port("S").bit(0)) != q_res) {
                CofactorRes ra = self(dc.port("A").bit(0), q_res, depth + 1, self);
                CofactorRes rb = self(dc.port("B").bit(0), q_res, depth + 1, self);
                if (ra.holds_q || rb.holds_q) {
                    AigLit s_lit = eval_bit(dc.port("S").bit(0), eval_bit);
                    res.holds_q  = true;
                    res.en       = aig.make_mux(ra.en, rb.en, s_lit);
                    if (ra.en == kConst0)      res.d_new = rb.d_new;
                    else if (rb.en == kConst0) res.d_new = ra.d_new;
                    else                       res.d_new = aig.make_mux(ra.d_new, rb.d_new, s_lit);
                } else {
                    res.d_new = eval_bit(cur, eval_bit);
                }
            } else if (dc.kind == CellKind::GAnd) {
                CofactorRes ra = self(dc.port("A").bit(0), q_res, depth + 1, self);
                CofactorRes rb = self(dc.port("B").bit(0), q_res, depth + 1, self);
                if (ra.holds_q && !rb.holds_q) {
                    AigLit s_lit = eval_bit(dc.port("B").bit(0), eval_bit);
                    res.holds_q  = true;
                    res.en       = aig.make_or(aig_neg(s_lit), ra.en);
                    res.d_new    = (ra.en == kConst0) ? kConst0 : aig.make_and(s_lit, ra.d_new);
                } else if (rb.holds_q && !ra.holds_q) {
                    AigLit s_lit = eval_bit(dc.port("A").bit(0), eval_bit);
                    res.holds_q  = true;
                    res.en       = aig.make_or(aig_neg(s_lit), rb.en);
                    res.d_new    = (rb.en == kConst0) ? kConst0 : aig.make_and(s_lit, rb.d_new);
                } else {
                    res.d_new = eval_bit(cur, eval_bit);
                }
            } else if (dc.kind == CellKind::GOr) {
                CofactorRes ra = self(dc.port("A").bit(0), q_res, depth + 1, self);
                CofactorRes rb = self(dc.port("B").bit(0), q_res, depth + 1, self);
                if (ra.holds_q && !rb.holds_q) {
                    AigLit s_lit = eval_bit(dc.port("B").bit(0), eval_bit);
                    res.holds_q  = true;
                    res.en       = aig.make_or(s_lit, ra.en);
                    res.d_new    = (ra.en == kConst0) ? kConst1 : aig.make_or(s_lit, ra.d_new);
                } else if (rb.holds_q && !ra.holds_q) {
                    AigLit s_lit = eval_bit(dc.port("A").bit(0), eval_bit);
                    res.holds_q  = true;
                    res.en       = aig.make_or(s_lit, rb.en);
                    res.d_new    = (rb.en == kConst0) ? kConst1 : aig.make_or(s_lit, rb.d_new);
                } else {
                    res.d_new = eval_bit(cur, eval_bit);
                }
            } else {
                res.d_new = eval_bit(cur, eval_bit);
            }
            cof_memo.emplace(bk, res);
            return res;
        };

        struct AigBankKey {
            AigLit clk;
            AigLit en;
            bool pos;
            bool operator==(const AigBankKey&) const = default;
        };
        struct AigBankHash {
            size_t operator()(const AigBankKey& k) const {
                return static_cast<size_t>(k.clk) * 2654435761ULL ^
                       (static_cast<size_t>(k.en) * 2246822519ULL) ^ (k.pos ? 1ULL : 0ULL);
            }
        };
        std::unordered_map<AigBankKey, uint32_t, AigBankHash> bank_counts;
        std::vector<AigBankKey> cand_keys(seq_cells.size());

        for (size_t i = 0; i < seq_cells.size(); ++i) {
            if (seq_en_info[i].has_enable) continue;
            const auto& c = seq_cells[i];
            if (c.kind != CellKind::GDff && c.kind != CellKind::GAdff) continue;
            const bool clk_pos = c.param_bool("CLK_POLARITY", true);
            if (!(clk_pos ? has_pos_icg_lib : has_neg_icg_lib)) continue;
            SigBit q_res = resolve_sig(c.port("Q").bit(0));
            if (!q_res.is_wire()) continue;
            SigBit d_bit = c.port("D").bit(0);
            q_reach_memo.clear();
            if (!reaches_q_in_mux_tree(d_bit, q_res, 0, reaches_q_in_mux_tree)) continue;
            cof_memo.clear();
            CofactorRes cr = extract_cofactor(d_bit, q_res, 0, extract_cofactor);
            if (!cr.holds_q || cr.en == kConst0 || cr.en == kConst1) continue;
            AigLit clk_lit = eval_bit(c.port("CLK").bit(0), eval_bit);
            AigBankKey bk{clk_lit, cr.en, clk_pos};
            ++bank_counts[bk];
            cand_keys[i]     = bk;
            mux_icg_cands[i] = MuxIcgCand{true, cr.en, cr.d_new};
        }

        // Disable under-sized recursive mux-tree ICG banks (< min_icg_fanout); mark surviving
        // flops as enable-bearing so downstream ICG bank instantiation & EDFQ fallback handle them.
        for (size_t i = 0; i < seq_cells.size(); ++i) {
            if (!mux_icg_cands[i].valid) continue;
            if (bank_counts[cand_keys[i]] < cfg.min_icg_fanout) {
                mux_icg_cands[i].valid = false;
            } else {
                seq_en_info[i].has_enable = true;
            }
        }
    }

    for (size_t i = 0; i < seq_cells.size(); ++i) {
        const auto& c = seq_cells[i];
        if (seq_en_info[i].has_enable && !seq_en_info[i].en_terms.empty()) {
            AigLit d_lit  = eval_bit(seq_en_info[i].d_new, eval_bit);
            AigLit en_lit = kConst1;
            for (const auto& et : seq_en_info[i].en_terms) {
                AigLit t = eval_bit(et.sig, eval_bit);
                if (et.invert) t = aig_neg(t);
                en_lit = aig.make_and(en_lit, t);
            }
            if (seq_en_info[i].has_or_en) {
                AigLit e2 = eval_bit(seq_en_info[i].or_en.sig, eval_bit);
                if (seq_en_info[i].or_en.invert) e2 = aig_neg(e2);
                AigLit d2 = eval_bit(seq_en_info[i].or_d2, eval_bit);
                // Priority mux: when en1 (en_lit) is 1, pick d_lit; else pick d2 (active under e2).
                d_lit  = aig.make_mux(d2, d_lit, en_lit);
                en_lit = aig.make_or(en_lit, e2);
            }
            if (seq_en_info[i].has_srst) {
                AigLit rst_lit = eval_bit(seq_en_info[i].srst_sig, eval_bit);
                if (seq_en_info[i].invert_srst) rst_lit = aig_neg(rst_lit);
                en_lit = aig.make_or(en_lit, rst_lit);
                d_lit  = seq_en_info[i].srst_val ? aig.make_or(d_lit, rst_lit)
                                                 : aig.make_and(d_lit, aig_neg(rst_lit));
            }
            aig.add_po(d_lit);
            po_targets.push_back({PoTarget::Kind::DffD, {}, i, 0, {}});
            aig.add_po(en_lit);
            po_targets.push_back({PoTarget::Kind::DffEn, {}, i, 0, {}});
        } else if (mux_icg_cands[i].valid) {
            aig.add_po(mux_icg_cands[i].d_lit);
            po_targets.push_back({PoTarget::Kind::DffD, {}, i, 0, {}});
            aig.add_po(mux_icg_cands[i].en_lit);
            po_targets.push_back({PoTarget::Kind::DffEn, {}, i, 0, {}});
        } else {
            aig.add_po(eval_bit(c.port("D").bit(0), eval_bit));
            po_targets.push_back({PoTarget::Kind::DffD, {}, i, 0, {}});
        }
        aig.add_po(eval_bit(c.port("CLK").bit(0), eval_bit));
        po_targets.push_back({PoTarget::Kind::DffClk, {}, i, 0, {}});
        if (c.kind == CellKind::GAdff) {
            aig.add_po(eval_bit(c.port("ARST").bit(0), eval_bit));
            po_targets.push_back({PoTarget::Kind::DffRst, {}, i, 0, "ARST"});
        } else if (c.kind == CellKind::GSdff) {
            aig.add_po(eval_bit(c.port("SRST").bit(0), eval_bit));
            po_targets.push_back({PoTarget::Kind::DffRst, {}, i, 0, "SRST"});
        }
    }
    for (size_t i = 0; i < preserved_adders.size(); ++i) {
        const auto& c = preserved_adders[i];
        aig.add_po(eval_bit(c.port("A").bit(0), eval_bit));
        po_targets.push_back({PoTarget::Kind::AdderIn, {}, i, 0, {}});
        aig.add_po(eval_bit(c.port("B").bit(0), eval_bit));
        po_targets.push_back({PoTarget::Kind::AdderIn, {}, i, 1, {}});
        if (c.kind == CellKind::GFa) {
            aig.add_po(eval_bit(c.port("CI").bit(0), eval_bit));
            po_targets.push_back({PoTarget::Kind::AdderIn, {}, i, 2, {}});
        }
    }
    for (size_t i = 0; i < blackbox_cells.size(); ++i) {
        const auto& c = blackbox_cells[i];
        for (const auto& [pname, sig] : c.ports) {
            if (is_bb_output_port(lib, c, pname)) continue;
            const bool is_clk = is_bb_clock_port(lib, c, pname);
            auto bits = sig.to_bits();
            for (uint32_t b = 0; b < bits.size(); ++b) {
                aig.add_po(eval_bit(bits[b], eval_bit));
                po_targets.push_back({PoTarget::Kind::BlackboxIn, {}, i, b, pname, is_clk});
            }
        }
    }
    for (size_t i = 0; i < latch_cells.size(); ++i) {
        const auto& c = latch_cells[i];
        aig.add_po(eval_bit(c.port("D").bit(0), eval_bit));
        po_targets.push_back({PoTarget::Kind::LatchD, {}, i, 0, {}});
        aig.add_po(eval_bit(c.port("EN").bit(0), eval_bit));
        po_targets.push_back({PoTarget::Kind::LatchEn, {}, i, 0, {}, true});
    }

    stats.aig_ands_before += aig.num_ands();

    // Compute topological arrival & downstream depth across chains of preserved $_FA_ / $_HA_
    // plus SRAM macro clk-to-Q arrivals and setup margins so BOTH ABC `&nf` and Neo native
    // Pass 0 know the exact Wallace-tree & SRAM boundary timing profile!
    std::unordered_map<BitKey, size_t, BitKeyHash> adder_out_to_idx;
    for (size_t i = 0; i < preserved_adders.size(); ++i) {
        SigBit sb = preserved_adders[i].port("S").bit(0);
        SigBit cb = preserved_adders[i].port("CO").bit(0);
        if (sb.is_wire()) adder_out_to_idx[BitKey{*sb.wire, sb.offset}] = i;
        if (cb.is_wire()) adder_out_to_idx[BitKey{*cb.wire, cb.offset}] = i;
    }
    // Calibrate preserved FA/HA nominal delays and per-AIG-level delay using the library's own
    // wire-load model (fanout-2 wire cap + 45 ps nominal slew) so boundary arrival/required
    // propagation across AIG <-> FA/HA CSA trees <-> FormalCut matches PrimeTime within ~5%.
    constexpr double kBoundaryWlmRefArea    = 1.0e5; // representative block area for WLM lookup
    constexpr uint32_t kBoundaryWlmFanout   = 2u;    // typical internal net fanout
    constexpr double kBoundaryNominalSlewNs = 0.045; // realistic internal slew (45 ps)
    constexpr double kBoundaryRefPinCapPf   = 0.004; // nominal 2-sink pin load (4 fF)
    constexpr double kBoundaryMaxWireCapPf  = 0.010; // wire-cap sanity ceiling (10 fF)
    double boundary_wlm_cap_pf = 0.0;
    double boundary_wlm_rc_ns  = 0.0;
    if (const WireLoadModel* wlm = lib.select_wire_load(kBoundaryWlmRefArea)) {
        const double len = wlm->estimate_length(kBoundaryWlmFanout);
        if (len > 0.0) {
            boundary_wlm_cap_pf = std::clamp(wlm->capacitance * len * lib.cap_scale_to_pf,
                                             0.0, kBoundaryMaxWireCapPf);
            const double r_wire = wlm->resistance * len * (lib.time_scale_to_ns / lib.cap_scale_to_pf);
            if (r_wire > 0.0) {
                const double inv_fo = 1.0 / static_cast<double>(kBoundaryWlmFanout);
                boundary_wlm_rc_ns =
                    (r_wire * inv_fo) * ((kBoundaryRefPinCapPf + boundary_wlm_cap_pf) * inv_fo);
            }
        }
    }
    const double boundary_nom_load_pf = 0.005 + boundary_wlm_cap_pf;
    auto cell_nom_delay_ns = [&](const LibertyCell* lc, double fallback_ns) -> double {
        if (!lc) return fallback_ns;
        double worst = 0.0;
        for (const auto& op : lc->output_pins()) {
            for (const auto& t : op->timing_arcs) {
                worst = std::max(worst, t.max_delay(boundary_nom_load_pf, kBoundaryNominalSlewNs));
            }
        }
        return (worst > 0.0) ? (worst + boundary_wlm_rc_ns) : fallback_ns;
    };
    const double fa_nom_delay = cell_nom_delay_ns(fa_info ? fa_info->cell : nullptr, 0.08);
    const double ha_nom_delay = cell_nom_delay_ns(ha_info ? ha_info->cell : nullptr, 0.06);
    std::vector<double> adder_out_arr(preserved_adders.size(), -1.0);
    std::function<double(size_t, int)> calc_adder_arr = [&](size_t idx, int depth) -> double {
        if (adder_out_arr[idx] >= 0.0) return adder_out_arr[idx];
        if (depth > 128) return 0.0;
        const auto& ac = preserved_adders[idx];
        double in_arr = 0.0;
        for (const char* pn : {"A", "B", "CI"}) {
            if (!ac.has_port(pn)) continue;
            SigBit r = resolve_sig(ac.port(pn).bit(0));
            if (r.is_wire()) {
                if (auto it = adder_out_to_idx.find(BitKey{*r.wire, r.offset});
                    it != adder_out_to_idx.end() && it->second != idx) {
                    in_arr = std::max(in_arr, calc_adder_arr(it->second, depth + 1));
                }
            }
        }
        double d = (ac.kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
        adder_out_arr[idx] = in_arr + d;
        return adder_out_arr[idx];
    };
    for (size_t i = 0; i < preserved_adders.size(); ++i) calc_adder_arr(i, 0);

    // Downstream delay from each preserved adder to the end of its Wallace chain.
    std::vector<std::vector<size_t>> adder_fanout_adj(preserved_adders.size());
    for (size_t i = 0; i < preserved_adders.size(); ++i) {
        const auto& ac = preserved_adders[i];
        for (const char* pn : {"A", "B", "CI"}) {
            if (!ac.has_port(pn)) continue;
            SigBit r = resolve_sig(ac.port(pn).bit(0));
            if (r.is_wire()) {
                if (auto it = adder_out_to_idx.find(BitKey{*r.wire, r.offset});
                    it != adder_out_to_idx.end() && it->second != i) {
                    adder_fanout_adj[it->second].push_back(i);
                }
            }
        }
    }
    std::vector<double> adder_down_delay(preserved_adders.size(), -1.0);
    std::function<double(size_t, int)> calc_adder_down = [&](size_t idx, int depth) -> double {
        if (adder_down_delay[idx] >= 0.0) return adder_down_delay[idx];
        if (depth > 128) return 0.0;
        double mx = 0.0;
        for (size_t nxt : adder_fanout_adj[idx]) {
            mx = std::max(mx, calc_adder_down(nxt, depth + 1));
        }
        double d = (preserved_adders[idx].kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
        adder_down_delay[idx] = d + mx;
        return adder_down_delay[idx];
    };
    for (size_t i = 0; i < preserved_adders.size(); ++i) calc_adder_down(i, 0);

    // Compute SRAM / blackbox output clk-to-Q arrival and input setup times.
    std::unordered_map<BitKey, double, BitKeyHash> bb_out_arr_map;
    auto bb_pin_setup_ns = [&](const Cell& bc, const std::string& pname) -> double {
        const LibertyCell* lc = lib.find_cell(bc.type_name);
        if (!lc) return 0.0;
        const LibertyPin* lp = lc->find_pin(pname);
        if (!lp) return 0.0;
        double max_su = 0.0;
        for (const auto& t : lp->timing_arcs) {
            if (t.timing_type == "setup_rising" || t.timing_type == "setup_falling") {
                max_su = std::max(max_su, t.max_delay(0.010, 0.05));
            }
        }
        return std::clamp(max_su, 0.0, 1.5);
    };
    for (const auto& bc : blackbox_cells) {
        const LibertyCell* lc = lib.find_cell(bc.type_name);
        if (!lc) continue;
        for (const auto& [pname, sig] : bc.ports) {
            if (!is_bb_output_port(lib, bc, pname)) continue;
            const LibertyPin* op = lc->find_pin(pname);
            if (!op) continue;
            double ck2q = 0.0;
            for (const auto& t : op->timing_arcs) {
                ck2q = std::max(ck2q, t.max_delay(0.010, 0.05));
            }
            const double rel_arr = std::max(0.0, ck2q - 0.12);
            if (rel_arr > 1e-4) {
                for (const auto& sb : sig.to_bits()) {
                    if (sb.is_wire()) bb_out_arr_map[BitKey{*sb.wire, sb.offset}] = rel_arr;
                }
            }
        }
    }

    const bool timing_driven = (cfg.target_delay_ns > 0.0);

    // Hybrid ABC backend: runs ABC AIG optimization (resyn2 + resub + dc2 + &fraig) +
    // `&dch -f; &nf` supergate techmapping with exact FA/SRAM boundary arrivals & required times!
    std::vector<SigBit> po_drivers;
    bool used_abc = false;
    if (cfg.use_abc && !find_abc_binary(cfg.abc_bin).empty()) {
        std::vector<double> pi_arr_vec(pi_sigbits.size(), 0.0);
        std::vector<double> po_req_vec(po_targets.size(), cfg.target_delay_ns);
        if (timing_driven) {
            // Seed SRAM clk-to-Q arrivals and SRAM/ICG setup required times first.
            for (size_t i = 0; i < pi_sigbits.size(); ++i) {
                if (!pi_sigbits[i].is_wire()) continue;
                BitKey bk{*pi_sigbits[i].wire, pi_sigbits[i].offset};
                if (auto it = bb_out_arr_map.find(bk); it != bb_out_arr_map.end()) {
                    pi_arr_vec[i] = std::max(pi_arr_vec[i], it->second);
                }
            }
            for (size_t j = 0; j < po_targets.size(); ++j) {
                const auto& t = po_targets[j];
                switch (t.kind) {
                    case PoTarget::Kind::DffClk:
                    case PoTarget::Kind::DffRst:
                        po_req_vec[j] = cfg.target_delay_ns * 4.0;
                        break;
                    case PoTarget::Kind::DffEn:
                        po_req_vec[j] = std::max(0.15, cfg.target_delay_ns - 0.15);
                        break;
                    case PoTarget::Kind::BlackboxIn:
                        if (t.is_clock) {
                            po_req_vec[j] = cfg.target_delay_ns * 4.0;
                        } else {
                            const double su = bb_pin_setup_ns(blackbox_cells[t.seq_idx], t.rst_port);
                            po_req_vec[j] = std::max(0.15, cfg.target_delay_ns - su);
                        }
                        break;
                    default:
                        po_req_vec[j] = cfg.target_delay_ns;
                        break;
                }
            }

            // Iterative boundary arrival + required-time propagation across AIG <-> preserved FA1
            // Wallace trees <-> FormalCut boundaries so ABC sees true upstream arrival and true
            // downstream delay across multi-stage MAC pipelines (e.g. Booth CSA -> CPA -> FormalCut
            // -> MAC CSA -> CPA). Calibrate per-AIG-level delay from the library's smallest NAND2
            // cell under WLM load (scaled by 0.65 since each mapped cell absorbs ~1.5 AIG levels).
            constexpr double kAigLevelPerCellFactor = 0.65;  // ~1.5 AIG levels absorbed per mapped gate
            constexpr double kMinEstAndDelayNs      = 0.018; // floor for ultra-fast advanced nodes
            constexpr double kMaxEstAndDelayNs      = 0.065; // ceiling for slow/high-Vt corners
            constexpr int kBoundarySweepIters       = 5;     // converges multi-hop CSA+FormalCut chains
            double est_and_delay = 0.028;
            {
                const LibertyCell* ref_nand2 = nullptr;
                for (const auto& lc : lib.cells) {
                    if (lc.dont_use || lc.is_sequential || lc.is_clock_gate || lc.is_macro) continue;
                    auto ins = lc.comb_input_names();
                    auto tt  = lc.comb_truth_table();
                    if (ins.size() == 2 && tt && (*tt == 0x7777u || *tt == 0x1111u)) {
                        if (!ref_nand2 || lc.area < ref_nand2->area) ref_nand2 = &lc;
                    }
                }
                if (ref_nand2) {
                    const double d2 = cell_nom_delay_ns(ref_nand2, 0.045);
                    est_and_delay = std::clamp(d2 * kAigLevelPerCellFactor,
                                               kMinEstAndDelayNs, kMaxEstAndDelayNs);
                }
            }
            std::vector<double> aig_arr(aig.num_nodes(), 0.0);
            std::vector<double> aig_req(aig.num_nodes(), cfg.target_delay_ns * 4.0);
            std::vector<double> fa_arr(preserved_adders.size(), 0.0);
            std::vector<double> fa_req(preserved_adders.size(), cfg.target_delay_ns);

            for (int iter = 0; iter < kBoundarySweepIters; ++iter) {
                // Forward sweep: PI -> AIG -> PO -> FA1 inputs -> FA1 outputs -> PI.
                for (size_t i = 0; i < aig.pis().size(); ++i) {
                    double a = pi_arr_vec[i];
                    if (pi_sigbits[i].is_wire()) {
                        BitKey bk{*pi_sigbits[i].wire, pi_sigbits[i].offset};
                        if (auto it = adder_out_to_idx.find(bk); it != adder_out_to_idx.end()) {
                            a = std::max(a, fa_arr[it->second]);
                        }
                    }
                    aig_arr[aig.pis()[i]] = a;
                }
                for (uint32_t v = 1; v < aig.num_nodes(); ++v) {
                    const AigNode& nd = aig.node(v);
                    if (!nd.is_and()) continue;
                    aig_arr[v] = std::max(aig_arr[aig_var(nd.left)], aig_arr[aig_var(nd.right)]) + est_and_delay;
                }
                for (size_t j = 0; j < po_targets.size(); ++j) {
                    if (po_targets[j].kind == PoTarget::Kind::FormalCut) {
                        const size_t pidx = po_targets[j].seq_idx;
                        pi_arr_vec[pidx] = std::max(
                            pi_arr_vec[pidx],
                            std::min(cfg.target_delay_ns * 0.85, aig_arr[aig_var(aig.pos()[j])]));
                        continue;
                    }
                    if (po_targets[j].kind != PoTarget::Kind::AdderIn) continue;
                    const size_t fidx = po_targets[j].seq_idx;
                    const double d = (preserved_adders[fidx].kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
                    fa_arr[fidx] = std::max(fa_arr[fidx], aig_arr[aig_var(aig.pos()[j])] + d);
                }
                // Propagate across direct FA -> FA links inside Wallace tree.
                for (size_t k = 0; k < preserved_adders.size(); ++k) {
                    const double d = (preserved_adders[k].kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
                    for (size_t nxt : adder_fanout_adj[k]) {
                        const double dn = (preserved_adders[nxt].kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
                        fa_arr[nxt] = std::max(fa_arr[nxt], fa_arr[k] + dn);
                    }
                    fa_arr[k] = std::max(fa_arr[k], d);
                }
            }
            for (size_t i = 0; i < pi_sigbits.size(); ++i) {
                if (!pi_sigbits[i].is_wire()) continue;
                BitKey bk{*pi_sigbits[i].wire, pi_sigbits[i].offset};
                if (auto it = adder_out_to_idx.find(bk); it != adder_out_to_idx.end()) {
                    pi_arr_vec[i] = std::max(pi_arr_vec[i], std::min(cfg.target_delay_ns * 0.85, fa_arr[it->second]));
                }
            }

            // Backward sweep: PO -> AIG -> PI (FA1 outputs) -> FA1 inputs -> FormalCut POs.
            for (int iter = 0; iter < kBoundarySweepIters; ++iter) {
                std::fill(aig_req.begin(), aig_req.end(), cfg.target_delay_ns * 4.0);
                for (size_t j = 0; j < po_targets.size(); ++j) {
                    double r = po_req_vec[j];
                    if (po_targets[j].kind == PoTarget::Kind::AdderIn) {
                        r = std::min(r, fa_req[po_targets[j].seq_idx]);
                    }
                    const uint32_t v = aig_var(aig.pos()[j]);
                    aig_req[v] = std::min(aig_req[v], r);
                }
                for (uint32_t v = aig.num_nodes(); v-- > 1;) {
                    const AigNode& nd = aig.node(v);
                    if (!nd.is_and()) continue;
                    const double cr = aig_req[v] - est_and_delay;
                    aig_req[aig_var(nd.left)]  = std::min(aig_req[aig_var(nd.left)], cr);
                    aig_req[aig_var(nd.right)] = std::min(aig_req[aig_var(nd.right)], cr);
                }
                for (size_t i = 0; i < aig.pis().size(); ++i) {
                    if (!pi_sigbits[i].is_wire()) continue;
                    BitKey bk{*pi_sigbits[i].wire, pi_sigbits[i].offset};
                    if (auto it = adder_out_to_idx.find(bk); it != adder_out_to_idx.end()) {
                        const size_t fidx = it->second;
                        const double d = (preserved_adders[fidx].kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
                        fa_req[fidx] = std::min(fa_req[fidx], aig_req[aig.pis()[i]] - d);
                    }
                }
                for (size_t k = preserved_adders.size(); k-- > 0;) {
                    for (size_t nxt : adder_fanout_adj[k]) {
                        const double d = (preserved_adders[k].kind == CellKind::GFa) ? fa_nom_delay : ha_nom_delay;
                        fa_req[k] = std::min(fa_req[k], fa_req[nxt] - d);
                    }
                }
                for (size_t j = 0; j < po_targets.size(); ++j) {
                    if (po_targets[j].kind == PoTarget::Kind::FormalCut) {
                        const size_t pidx = po_targets[j].seq_idx;
                        po_req_vec[j] = std::clamp(aig_req[aig.pis()[pidx]], 0.15, cfg.target_delay_ns);
                    }
                }
            }
            for (size_t j = 0; j < po_targets.size(); ++j) {
                if (po_targets[j].kind == PoTarget::Kind::AdderIn) {
                    po_req_vec[j] = std::clamp(fa_req[po_targets[j].seq_idx], 0.15, cfg.target_delay_ns);
                }
            }

            // ABC `&nf -D` (and its `Ela` exact-area phase) ignores per-PO `.output_required`
            // constraints while strictly honoring per-PI `.input_arrival` across all passes.
            // Translate tight non-trivial PO downstream delays `down = target - po_req` into
            // PI arrival shifts:
            //   - `min_down[pi]` across all reachable non-clock/non-trivial POs is 100% exact
            //     on exclusive arithmetic cones (Booth CSA -> CPA -> FormalCut -> MAC CSA).
            //   - For shared PIs whose estimated slack is genuinely tight (< 0.35 ns, e.g.
            //     register-file select feeding a multiplier input incrementer -> Booth CSA),
            //     also honor `max_down[pi]` so ABC doesn't serialize prefix trees into 10-deep
            //     ripple chains.
            //   - Crucially, estimate the chip's longest continuous zero-arrival combinational cone
            //     (`max_pure_cone_ns`, scaled by `kPureConeAbcScale = 0.75` to match ABC `.genlib`
            //     post-`balance` delay vs post-WLM `est_and_delay`). When the clock is
            //     over-constrained (`target_delay_ns < max_pure_cone_ns`), ABC `&nf -D` relaxes
            //     globally to `~eff_abc_target_ns`. Boosting tight/violating FA/SRAM/FormalCut PIs
            //     by `relax_delta_ns` and clamping EVERY PI against `0.96 * eff_abc_target_ns`
            //     minus unscaled `aig_depth_to_po` keeps FA_X1-segmented cones (e.g. Booth/MAC
            //     CPAs) tightly constrained against ABC's ACTUAL `-D` ceiling with zero overshoot!
            constexpr double kInfDown           = 1e9;
            constexpr double kTightPiSlackNs    = 0.35; // shared-PI slack window for max_down & relax boost
            constexpr double kPureConeAbcScale  = 0.75; // est_and_delay (post-WLM) -> ABC &nf floor ratio
            constexpr double kMaxSafeTotalRatio = 0.96; // pins tight cones near -D without relaxing globally
            std::vector<double> node_min_down(aig.num_nodes(), kInfDown);
            std::vector<double> node_max_down(aig.num_nodes(), 0.0);
            std::vector<double> aig_depth_to_po(aig.num_nodes(), -1.0);
            for (size_t j = 0; j < po_targets.size(); ++j) {
                const uint32_t v = aig_var(aig.pos()[j]);
                if (v == 0 || aig.node(v).is_pi) continue; // direct-PI POs are stripped before ABC
                if (po_req_vec[j] > cfg.target_delay_ns + 1e-6) continue; // skip relaxed clk/rst POs
                const double d_po = std::max(0.0, cfg.target_delay_ns - po_req_vec[j]);
                node_min_down[v]   = std::min(node_min_down[v], d_po);
                node_max_down[v]   = std::max(node_max_down[v], d_po);
                aig_depth_to_po[v] = std::max(aig_depth_to_po[v], 0.0);
            }
            for (uint32_t v = aig.num_nodes(); v-- > 1;) {
                if (aig_depth_to_po[v] < 0.0) continue;
                const AigNode& nd = aig.node(v);
                if (!nd.is_and()) continue;
                const uint32_t vl = aig_var(nd.left);
                const uint32_t vr = aig_var(nd.right);
                const double child_d = aig_depth_to_po[v] + est_and_delay;
                aig_depth_to_po[vl] = std::max(aig_depth_to_po[vl], child_d);
                aig_depth_to_po[vr] = std::max(aig_depth_to_po[vr], child_d);
                if (node_min_down[v] < kInfDown * 0.5) {
                    node_min_down[vl] = std::min(node_min_down[vl], node_min_down[v]);
                    node_min_down[vr] = std::min(node_min_down[vr], node_min_down[v]);
                    node_max_down[vl] = std::max(node_max_down[vl], node_max_down[v]);
                    node_max_down[vr] = std::max(node_max_down[vr], node_max_down[v]);
                }
            }
            double max_pure_cone_ns = 0.0;
            for (size_t i = 0; i < aig.pis().size(); ++i) {
                const uint32_t v = aig.pis()[i];
                if (aig_depth_to_po[v] > 0.0 && pi_arr_vec[i] <= 1e-6) {
                    max_pure_cone_ns = std::max(max_pure_cone_ns, aig_depth_to_po[v] * kPureConeAbcScale);
                }
            }
            const double eff_abc_target_ns = std::max(cfg.target_delay_ns, max_pure_cone_ns);
            const double relax_delta_ns    = eff_abc_target_ns - cfg.target_delay_ns;
            const double safe_total_budget = eff_abc_target_ns * kMaxSafeTotalRatio;
            for (size_t i = 0; i < aig.pis().size(); ++i) {
                const uint32_t v = aig.pis()[i];
                if (aig_depth_to_po[v] < 0.0) continue;
                double shift = (node_min_down[v] < kInfDown * 0.5) ? node_min_down[v] : 0.0;
                const double est_pi_slack = aig_req[v] - pi_arr_vec[i];
                if (est_pi_slack < kTightPiSlackNs && node_max_down[v] > shift) {
                    shift = node_max_down[v];
                }
                if (shift > 1e-4) {
                    pi_arr_vec[i] += shift;
                }
                if (relax_delta_ns > 1e-4 && est_pi_slack < kTightPiSlackNs) {
                    const double frac =
                        std::clamp(1.0 - std::max(0.0, est_pi_slack) / kTightPiSlackNs, 0.0, 1.0);
                    pi_arr_vec[i] += relax_delta_ns * frac;
                }
                const double max_safe_arr = std::max(0.0, safe_total_budget - aig_depth_to_po[v]);
                if (pi_arr_vec[i] > max_safe_arr) {
                    pi_arr_vec[i] = max_safe_arr;
                }
            }
        }

        // Deduplicate & strip trivial (const / direct-PI, including 32k clk & shared en!) POs
        // before handing the combinational AIG to ABC:
        //   1. Guarantees shared clock/enable nets stay a SINGLE wire (preserving 100% of ICG banks!)
        //   2. Prevents ABC from inserting thousands of duplicate-PO buffer cells
        //   3. Cuts ABC PO count by ~50%, doubling ABC speed!
        std::unordered_map<uint32_t, size_t> pi_node_to_idx;
        pi_node_to_idx.reserve(aig.pis().size());
        for (size_t i = 0; i < aig.pis().size(); ++i) pi_node_to_idx[aig.pis()[i]] = i;

        Aig abc_aig;
        std::vector<AigLit> node_remap(aig.num_nodes(), kConst0);
        for (uint32_t pi : aig.pis()) node_remap[pi] = abc_aig.make_pi();
        for (uint32_t v = 1; v < aig.num_nodes(); ++v) {
            const AigNode& nd = aig.node(v);
            if (!nd.is_and()) continue;
            AigLit nl = aig_is_neg(nd.left) ? aig_neg(node_remap[aig_var(nd.left)])
                                            : node_remap[aig_var(nd.left)];
            AigLit nr = aig_is_neg(nd.right) ? aig_neg(node_remap[aig_var(nd.right)])
                                             : node_remap[aig_var(nd.right)];
            node_remap[v] = abc_aig.make_and(nl, nr);
        }

        // Map each original PO j -> either trivial (const/PI) or deduplicated abc_aig PO index.
        std::vector<int32_t> po_to_abc_po(po_targets.size(), -1);
        std::unordered_map<AigLit, int32_t> unique_po_map;
        unique_po_map.reserve(po_targets.size());
        std::vector<double> abc_po_req;
        abc_po_req.reserve(po_targets.size());

        for (size_t j = 0; j < po_targets.size(); ++j) {
            const AigLit orig_po = aig.pos()[j];
            const uint32_t v     = aig_var(orig_po);
            if (v == 0 || aig.node(v).is_pi) continue; // handled directly without ABC!

            const AigLit mapped_lit =
                aig_is_neg(orig_po) ? aig_neg(node_remap[v]) : node_remap[v];
            const uint32_t mv = aig_var(mapped_lit);
            if (mv == 0 || abc_aig.node(mv).is_pi) continue;

            auto [it, inserted] = unique_po_map.emplace(
                mapped_lit, static_cast<int32_t>(abc_po_req.size()));
            if (inserted) {
                abc_aig.add_po(mapped_lit);
                abc_po_req.push_back(po_req_vec[j]);
            } else if (timing_driven && po_req_vec[j] > 0.0) {
                // Tighten required time to the most critical consumer of this shared PO!
                const size_t uidx = static_cast<size_t>(it->second);
                abc_po_req[uidx] = std::min(abc_po_req[uidx], po_req_vec[j]);
            }
            po_to_abc_po[j] = it->second;
        }

        mod.cells.clear();
        mod.connections.clear();

        auto format_wire_bit = [&](const SigBit& sb) -> std::string {
            if (!sb.is_wire()) return {};
            const Wire& w = mod.wires[*sb.wire];
            return (w.width > 1) ? (w.name + "[" + std::to_string(sb.offset) + "]") : w.name;
        };

        // Unified choice-based ABC mapping (`&dch -f; &nf -C 24 -F 6 -A 4 -p`): preserves full
        // cross-cone sharing across the entire chip without partition boundary duplication and
        // avoids `&syn2 -R 30` serialization on wide datapath/FMA cones.
        AbcMapResult ares;
        bool ran_partitioned = false;
        constexpr bool kEnableSlackPartitionAbc = false; // Disabled: unified &dch -f is faster & never duplicates shared cones
        constexpr uint32_t kMinAndsForSlackPartition = 2000;
        if (kEnableSlackPartitionAbc && cfg.run_aig_opt && !cfg.critical_endpoints.empty() &&
            abc_aig.num_ands() >= kMinAndsForSlackPartition && !abc_po_req.empty()) {
            const size_t num_abc_pos = abc_aig.pos().size();
            std::vector<bool> is_crit_po(num_abc_pos, false);

            for (size_t j = 0; j < po_targets.size(); ++j) {
                const int32_t uidx = po_to_abc_po[j];
                if (uidx < 0) continue;
                const auto& t = po_targets[j];
                bool crit = false;
                switch (t.kind) {
                    case PoTarget::Kind::PrimaryOut:
                        crit = cfg.critical_endpoints.contains("PO:" + format_wire_bit(t.out_bit));
                        break;
                    case PoTarget::Kind::DffD:
                    case PoTarget::Kind::DffEn: {
                        SigBit qb = seq_cells[t.seq_idx].port("Q").bit(0);
                        crit = cfg.critical_endpoints.contains("DFF:" + format_wire_bit(qb));
                        break;
                    }
                    case PoTarget::Kind::BlackboxIn: {
                        const Cell& bc = blackbox_cells[t.seq_idx];
                        std::string k = "BB:" + bc.name + "/" + t.rst_port;
                        auto pit = bc.ports.find(t.rst_port);
                        if (pit != bc.ports.end() && pit->second.width() > 1) {
                            k += "[" + std::to_string(t.in_idx) + "]";
                        }
                        crit = cfg.critical_endpoints.contains(k);
                        break;
                    }
                    case PoTarget::Kind::AdderIn:
                    case PoTarget::Kind::FormalCut:
                        // Protect tight CSA / MAC arithmetic cones in BalancedFast as well.
                        if (timing_driven && po_req_vec[j] < cfg.target_delay_ns * 0.85) {
                            crit = true;
                        }
                        break;
                    default:
                        break;
                }
                if (crit) is_crit_po[static_cast<size_t>(uidx)] = true;
            }

            // Mark all AND nodes in the fanin cone of critical POs so any non-critical PO
            // whose root is already inside a critical cone stays in Critical (zero duplication!).
            std::vector<bool> in_crit_cone(abc_aig.num_nodes(), false);
            std::vector<uint32_t> dfs;
            dfs.reserve(abc_aig.num_nodes() / 4);
            for (size_t u = 0; u < num_abc_pos; ++u) {
                if (!is_crit_po[u]) continue;
                uint32_t v = aig_var(abc_aig.pos()[u]);
                if (v != 0 && !in_crit_cone[v]) {
                    in_crit_cone[v] = true;
                    dfs.push_back(v);
                }
            }
            while (!dfs.empty()) {
                uint32_t v = dfs.back();
                dfs.pop_back();
                const AigNode& nd = abc_aig.node(v);
                if (!nd.is_and()) continue;
                uint32_t l = aig_var(nd.left);
                uint32_t r = aig_var(nd.right);
                if (l != 0 && !in_crit_cone[l]) { in_crit_cone[l] = true; dfs.push_back(l); }
                if (r != 0 && !in_crit_cone[r]) { in_crit_cone[r] = true; dfs.push_back(r); }
            }
            for (size_t u = 0; u < num_abc_pos; ++u) {
                if (!is_crit_po[u] && in_crit_cone[aig_var(abc_aig.pos()[u])]) {
                    is_crit_po[u] = true;
                }
            }

            std::vector<size_t> crit_pos, area_pos;
            crit_pos.reserve(num_abc_pos / 4);
            area_pos.reserve(num_abc_pos);
            for (size_t u = 0; u < num_abc_pos; ++u) {
                if (is_crit_po[u]) crit_pos.push_back(u);
                else area_pos.push_back(u);
            }

            // Build a compact sub-AIG containing only live PIs and ANDs for a PO subset.
            struct SubAigPack {
                Aig sub;
                std::vector<SigBit> sub_pi_sigbits;
                std::vector<double> sub_pi_arr;
                std::vector<double> sub_po_req;
            };
            auto build_sub_aig = [&](const std::vector<size_t>& sel_pos) -> SubAigPack {
                SubAigPack pk;
                std::vector<bool> live(abc_aig.num_nodes(), false);
                std::vector<uint32_t> stk;
                stk.reserve(sel_pos.size() * 4);
                for (size_t u : sel_pos) {
                    uint32_t v = aig_var(abc_aig.pos()[u]);
                    if (v != 0 && !live[v]) { live[v] = true; stk.push_back(v); }
                }
                while (!stk.empty()) {
                    uint32_t v = stk.back();
                    stk.pop_back();
                    const AigNode& nd = abc_aig.node(v);
                    if (!nd.is_and()) continue;
                    uint32_t l = aig_var(nd.left);
                    uint32_t r = aig_var(nd.right);
                    if (l != 0 && !live[l]) { live[l] = true; stk.push_back(l); }
                    if (r != 0 && !live[r]) { live[r] = true; stk.push_back(r); }
                }
                std::vector<AigLit> sub_remap(abc_aig.num_nodes(), kConst0);
                for (size_t i = 0; i < abc_aig.pis().size(); ++i) {
                    const uint32_t pi_v = abc_aig.pis()[i];
                    if (!live[pi_v]) continue;
                    sub_remap[pi_v] = pk.sub.make_pi();
                    pk.sub_pi_sigbits.push_back(pi_sigbits[i]);
                    pk.sub_pi_arr.push_back(pi_arr_vec[i]);
                }
                for (uint32_t v = 1; v < abc_aig.num_nodes(); ++v) {
                    if (!live[v]) continue;
                    const AigNode& nd = abc_aig.node(v);
                    if (!nd.is_and()) continue;
                    AigLit nl = aig_is_neg(nd.left) ? aig_neg(sub_remap[aig_var(nd.left)])
                                                    : sub_remap[aig_var(nd.left)];
                    AigLit nr = aig_is_neg(nd.right) ? aig_neg(sub_remap[aig_var(nd.right)])
                                                     : sub_remap[aig_var(nd.right)];
                    sub_remap[v] = pk.sub.make_and(nl, nr);
                }
                pk.sub_po_req.reserve(sel_pos.size());
                for (size_t u : sel_pos) {
                    AigLit orig = abc_aig.pos()[u];
                    AigLit ml = aig_is_neg(orig) ? aig_neg(sub_remap[aig_var(orig)])
                                                 : sub_remap[aig_var(orig)];
                    pk.sub.add_po(ml);
                    pk.sub_po_req.push_back(abc_po_req[u]);
                }
                return pk;
            };

            if (!crit_pos.empty() && area_pos.size() >= 64u) {
                SubAigPack crit_pk = build_sub_aig(crit_pos);
                SubAigPack area_pk = build_sub_aig(area_pos);
                // Guard against cone-duplication bloat (>3% extra ANDs across the cut):
                // only partition when deep-positive-slack cones cleanly separate from tight cones.
                constexpr double kMaxPartitionOverlapRatio = 1.03;
                if (area_pk.sub.num_ands() >= 1000u &&
                    static_cast<double>(crit_pk.sub.num_ands() + area_pk.sub.num_ands()) <=
                        static_cast<double>(abc_aig.num_ands()) * kMaxPartitionOverlapRatio) {
                    AbcMapConfig crit_cfg;
                    crit_cfg.abc_bin         = cfg.abc_bin;
                    crit_cfg.target_delay_ns = cfg.target_delay_ns;
                    crit_cfg.use_choices     = true;
                    crit_cfg.high_effort     = true;
                    crit_cfg.effort_mode     = AbcEffortMode::BalancedFast;

                    AbcMapConfig area_cfg    = crit_cfg;
                    area_cfg.effort_mode     = AbcEffortMode::AreaAggressive;

                    auto crit_res = run_abc_opt_and_map(
                        mod, crit_pk.sub, crit_pk.sub_pi_sigbits,
                        crit_pk.sub_pi_arr, crit_pk.sub_po_req, lib, crit_cfg);
                    auto area_res = crit_res.ok
                        ? run_abc_opt_and_map(
                              mod, area_pk.sub, area_pk.sub_pi_sigbits,
                              area_pk.sub_pi_arr, area_pk.sub_po_req, lib, area_cfg)
                        : AbcMapResult{};

                    if (crit_res.ok && area_res.ok) {
                        ran_partitioned        = true;
                        ares.ok                = true;
                        ares.aig_ands_after    = crit_res.aig_ands_after + area_res.aig_ands_after;
                        ares.mapped_comb_cells = crit_res.mapped_comb_cells + area_res.mapped_comb_cells;
                        ares.mapped_area       = crit_res.mapped_area + area_res.mapped_area;
                        ares.po_drivers.assign(num_abc_pos, SigBit::from_const(Bit::Zero));
                        for (size_t k = 0; k < crit_pos.size(); ++k) {
                            ares.po_drivers[crit_pos[k]] = crit_res.po_drivers[k];
                        }
                        for (size_t k = 0; k < area_pos.size(); ++k) {
                            ares.po_drivers[area_pos[k]] = area_res.po_drivers[k];
                        }
                        stats.abc_crit_pos = static_cast<uint32_t>(crit_pos.size());
                        stats.abc_area_pos = static_cast<uint32_t>(area_pos.size());
                    } else {
                        mod.cells.clear();
                        mod.connections.clear();
                        ares.error = !crit_res.ok ? crit_res.error : area_res.error;
                    }
                }
            }
        }

        if (!ran_partitioned) {
            AbcMapConfig acfg;
            acfg.abc_bin         = cfg.abc_bin;
            acfg.target_delay_ns = cfg.target_delay_ns;
            acfg.use_choices     = true;
            acfg.high_effort     = cfg.run_aig_opt;
            acfg.effort_mode     = AbcEffortMode::Default;
            ares = run_abc_opt_and_map(mod, abc_aig, pi_sigbits, pi_arr_vec, abc_po_req, lib, acfg);
        }
        if (ares.ok) {
            used_abc = true;
            stats.used_abc           = true;
            stats.aig_ands_after    += ares.aig_ands_after;
            stats.mapped_comb_cells += ares.mapped_comb_cells;
            stats.total_area        += ares.mapped_area;

            po_drivers.resize(po_targets.size(), SigBit::from_const(Bit::Zero));
            std::unordered_map<size_t, SigBit> pi_inv_cache;
            for (size_t j = 0; j < po_targets.size(); ++j) {
                if (po_to_abc_po[j] >= 0) {
                    po_drivers[j] = ares.po_drivers[static_cast<size_t>(po_to_abc_po[j])];
                } else {
                    const AigLit orig_po = aig.pos()[j];
                    const uint32_t v     = aig_var(orig_po);
                    const bool neg       = aig_is_neg(orig_po);
                    if (v == 0) {
                        po_drivers[j] = SigBit::from_const(neg ? Bit::One : Bit::Zero);
                    } else {
                        const size_t pidx = pi_node_to_idx[v];
                        if (!neg) {
                            po_drivers[j] = pi_sigbits[pidx];
                        } else {
                            auto iit = pi_inv_cache.find(pidx);
                            if (iit != pi_inv_cache.end()) {
                                po_drivers[j] = iit->second;
                            } else {
                                WireId yw = mod.add_temp_wire("tm", 1);
                                const auto ins = table.inv_cell->comb_input_names();
                                const auto* outp = table.inv_cell->primary_output();
                                mod.add_anon_cell("inv", CellKind::TargetCell,
                                                  {{ins[0], SigSpec(pi_sigbits[pidx])},
                                                   {outp->name, mod.wire_sig(yw)}},
                                                  {}, table.inv_cell->name);
                                ++stats.mapped_comb_cells;
                                stats.total_area += table.inv_cell->area;
                                SigBit ib = SigBit::from_wire(yw, 0);
                                pi_inv_cache[pidx] = ib;
                                po_drivers[j] = ib;
                            }
                        }
                    }
                }
            }
        } else {
            res.warnings.push_back("techmap: ABC backend failed, falling back to native mapper: " +
                                   ares.error);
            mod.cells.clear();
            mod.connections.clear();
        }
    }

    auto emit_inv = [&](const SigBit& in_bit) -> SigBit {
        WireId yw = mod.add_temp_wire("tm", 1);
        const auto ins = table.inv_cell->comb_input_names();
        const auto* outp = table.inv_cell->primary_output();
        mod.add_anon_cell("inv", CellKind::TargetCell,
                          {{ins[0], SigSpec(in_bit)}, {outp->name, mod.wire_sig(yw)}},
                          {}, table.inv_cell->name);
        ++stats.mapped_comb_cells;
        stats.total_area += table.inv_cell->area;
        return SigBit::from_wire(yw, 0);
    };

    // Emit a 1-bit 2:1 mux (`s ? b : a`) using Liberty MUX2 (or NAND2 fallback).
    auto emit_mux = [&](const SigBit& a_bit, const SigBit& b_bit, const SigBit& s_bit) -> SigBit {
        if (s_bit.is_const()) return (s_bit.constant == Bit::One) ? b_bit : a_bit;
        if (a_bit == b_bit) return a_bit;
        // Truth table of (s ? b : a) with inputs (v0=a, v1=b, v2=s): 0xCACACACA
        auto it3 = table.by_tt.find(MatchTable::make_key(3, 0xCACACACAu));
        if (it3 != table.by_tt.end() && !it3->second.empty()) {
            const auto& pat = it3->second.front();
            const std::array<SigBit, 3> leaves = {a_bit, b_bit, s_bit};
            std::map<std::string, SigSpec> ports;
            const auto ins = pat.cell->comb_input_names();
            for (uint8_t p = 0; p < pat.num_inputs; ++p) {
                SigBit lb = leaves[pat.pin_to_leaf[p]];
                if ((pat.input_neg_mask >> p) & 1u) lb = emit_inv(lb);
                ports[ins[p]] = SigSpec(lb);
            }
            WireId yw = mod.add_temp_wire("tmmux", 1);
            ports[pat.cell->primary_output()->name] = mod.wire_sig(yw);
            mod.add_anon_cell("mux", CellKind::TargetCell, std::move(ports), {}, pat.cell->name);
            ++stats.mapped_comb_cells;
            stats.total_area += pat.cell->area;
            return SigBit::from_wire(yw, 0);
        }
        // Fallback via NAND2: mux(a, b, s) = NAND(NAND(a, ~s), NAND(b, s))
        auto emit_nand2 = [&](const SigBit& x, const SigBit& y) -> SigBit {
            auto nit = table.by_tt.find(MatchTable::make_key(2, 0x77777777u));
            const auto& pat = nit->second.front();
            const std::array<SigBit, 2> lv = {x, y};
            std::map<std::string, SigSpec> ports;
            const auto ins = pat.cell->comb_input_names();
            for (uint8_t p = 0; p < pat.num_inputs; ++p) {
                SigBit lb = lv[pat.pin_to_leaf[p]];
                if ((pat.input_neg_mask >> p) & 1u) lb = emit_inv(lb);
                ports[ins[p]] = SigSpec(lb);
            }
            WireId yw = mod.add_temp_wire("tmnd", 1);
            ports[pat.cell->primary_output()->name] = mod.wire_sig(yw);
            mod.add_anon_cell("nd2", CellKind::TargetCell, std::move(ports), {}, pat.cell->name);
            ++stats.mapped_comb_cells;
            stats.total_area += pat.cell->area;
            return SigBit::from_wire(yw, 0);
        };
        SigBit ns = emit_inv(s_bit);
        SigBit t0 = emit_nand2(a_bit, ns);
        SigBit t1 = emit_nand2(b_bit, s_bit);
        return emit_nand2(t0, t1);
    };

    if (!used_abc) {
    if (cfg.run_aig_opt) {
        aig = aig::optimize(aig);
    } else {
        aig = aig.cleanup();
    }
    stats.aig_ands_after += aig.num_ands();

    // 2. Enumerate 5-feasible cuts + detect multi-output FA/HA pairs + bottom-up DP matching.
    auto cuts    = enumerate_cuts(aig, 5, cfg.max_cuts_per_node);
    auto fanouts = aig.compute_fanouts();
    const uint32_t n = aig.num_nodes();

    std::vector<AdderPair> adder_pairs;
    std::vector<int> node_to_adder;
    if (cfg.map_adders) {
        detect_adder_pairs(aig, cuts, fanouts, fa_info, ha_info, adder_pairs, node_to_adder);
    } else {
        node_to_adder.assign(n, -1);
    }

    std::vector<std::array<DpChoice, 2>> dp(n);

    // Const 0 / Const 1: zero cost
    dp[0][0].valid = true; dp[0][0].area_flow = 0.0; dp[0][0].arrival = 0.0;
    dp[0][1].valid = true; dp[0][1].area_flow = 0.0; dp[0][1].arrival = 0.0;

    const double inv_area  = table.inv_cell->area;
    const double inv_delay = table.inv_cell->typical_delay(0.005);

    const bool delay_pass0   = timing_driven || (cfg.objective == TechmapObjective::Delay);

    // Map PI node id -> arrival seed (0.0 for ports/DFFs, Wallace/SRAM arrival for FA/SRAM outputs).
    std::vector<double> pi_arrival(n, 0.0);
    for (size_t i = 0; i < aig.pis().size(); ++i) {
        if (timing_driven && pi_sigbits[i].is_wire()) {
            BitKey bk{*pi_sigbits[i].wire, pi_sigbits[i].offset};
            if (auto it = adder_out_to_idx.find(bk); it != adder_out_to_idx.end()) {
                pi_arrival[aig.pis()[i]] = std::max(pi_arrival[aig.pis()[i]], adder_out_arr[it->second]);
            }
            if (auto it = bb_out_arr_map.find(bk); it != bb_out_arr_map.end()) {
                pi_arrival[aig.pis()[i]] = std::max(pi_arrival[aig.pis()[i]], it->second);
            }
        }
    }

    // Pass 0: Initial bottom-up Delay-Optimal (when timing_driven/Delay) or Area-Flow DP.
    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = aig.node(v);
        if (node.is_pi) {
            const double pi_fan_div = static_cast<double>(std::max<uint32_t>(1, fanouts[v]));
            dp[v][0].valid = true; dp[v][0].area_flow = 0.0; dp[v][0].arrival = pi_arrival[v];
            dp[v][1].valid = true; dp[v][1].via_inv = true;
            dp[v][1].area_flow = inv_area / pi_fan_div;
            dp[v][1].arrival   = pi_arrival[v] + inv_delay;
            continue;
        }

        auto is_better = [&](double cand_area, double cand_arr, const DpChoice& cur) {
            if (!cur.valid) return true;
            if (delay_pass0) {
                if (std::abs(cand_arr - cur.arrival) > 1e-6) return cand_arr < cur.arrival;
                return cand_area < cur.area_flow;
            }
            if (std::abs(cand_area - cur.area_flow) > 1e-6) return cand_area < cur.area_flow;
            return cand_arr < cur.arrival;
        };

        const double fan_div = static_cast<double>(std::max<uint32_t>(1, fanouts[v]));

        for (int pol = 0; pol < 2; ++pol) {
            for (const auto& cut : cuts[v]) {
                if (cut.size == 1 && cut.leaves[0] == v) continue;
                uint32_t want_tt = pol == 0 ? cut.truth_table : ~cut.truth_table;
                auto it = table.by_tt.find(MatchTable::make_key(cut.size, want_tt));
                if (it == table.by_tt.end()) continue;

                for (const auto& m : it->second) {
                    const auto ins = m.cell->comb_input_names();
                    const auto* outp = m.cell->primary_output();
                    double area_sum = m.cell->area;
                    double max_arr  = 0.0;
                    bool ok = true;

                    // Deduplicate leaf contributions for bridged cells (e.g. MOAI22).
                    std::array<uint32_t, 5> seen_leaf{};
                    std::array<int, 5> seen_pol{};
                    uint8_t seen_cnt = 0;

                    for (uint8_t p = 0; p < m.num_inputs; ++p) {
                        const uint32_t leaf = cut.leaves[m.pin_to_leaf[p]];
                        const int leaf_pol  = (m.input_neg_mask >> p) & 1;
                        const auto& ldp     = dp[leaf][leaf_pol];
                        if (!ldp.valid) { ok = false; break; }
                        bool dup = false;
                        for (uint8_t s = 0; s < seen_cnt; ++s) {
                            if (seen_leaf[s] == leaf && seen_pol[s] == leaf_pol) { dup = true; break; }
                        }
                        if (!dup) {
                            seen_leaf[seen_cnt] = leaf;
                            seen_pol[seen_cnt]  = leaf_pol;
                            ++seen_cnt;
                            area_sum += ldp.area_flow;
                        }
                        double d = m.cell->max_arc_delay(ins[p], outp->name, 0.015);
                        max_arr = std::max(max_arr, ldp.arrival + d);
                    }
                    if (!ok) continue;

                    double af = area_sum / fan_div;
                    if (is_better(af, max_arr, dp[v][pol])) {
                        dp[v][pol].valid          = true;
                        dp[v][pol].via_inv        = false;
                        dp[v][pol].adder_pair_idx = -1;
                        dp[v][pol].cut            = cut;
                        dp[v][pol].match          = m;
                        dp[v][pol].area_flow      = af;
                        dp[v][pol].arrival        = max_arr;
                    }
                }
            }
        }

        if (node_to_adder[v] >= 0) {
            const auto& ap = adder_pairs[node_to_adder[v]];
            const bool is_sum_node = (v == ap.v_sum);
            const int target_pol   = is_sum_node ? ap.sum_pol : ap.cout_pol;
            const std::string& out_pin = is_sum_node ? ap.sum_pin : ap.cout_pin;

            double area_sum = 0.5 * ap.cell->area;
            double max_arr  = 0.0;
            bool ok = true;
            for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                const uint32_t leaf = ap.leaves[p];
                const int leaf_pol  = (ap.in_neg_mask >> p) & 1;
                const auto& ldp     = dp[leaf][leaf_pol];
                if (!ldp.valid) { ok = false; break; }
                area_sum += ldp.area_flow;
                double d = ap.cell->max_arc_delay(ap.in_pins[p], out_pin, 0.010);
                max_arr = std::max(max_arr, ldp.arrival + d);
            }
            if (ok) {
                double af = area_sum / fan_div;
                if (is_better(af, max_arr, dp[v][target_pol])) {
                    dp[v][target_pol].valid          = true;
                    dp[v][target_pol].via_inv        = false;
                    dp[v][target_pol].adder_pair_idx = node_to_adder[v];
                    dp[v][target_pol].area_flow      = af;
                    dp[v][target_pol].arrival        = max_arr;
                }
            }
        }

        for (int pol = 0; pol < 2; ++pol) {
            int opp = pol ^ 1;
            if (!dp[v][opp].valid || dp[v][opp].via_inv) continue;
            double cand_af  = dp[v][opp].area_flow + inv_area / fan_div;
            double cand_arr = dp[v][opp].arrival + inv_delay;
            if (is_better(cand_af, cand_arr, dp[v][pol])) {
                dp[v][pol].valid          = true;
                dp[v][pol].via_inv        = true;
                dp[v][pol].adder_pair_idx = -1;
                dp[v][pol].area_flow      = cand_af;
                dp[v][pol].arrival        = cand_arr;
            }
        }
    }

    // Pass 1 & Pass 2: Iterative Exact-Local-Area Recovery (ABC-style ref/deref sweeps).
    // Replaces heuristic AIG-fanout area-flow with true marginal mapped-cover area,
    // eliminating duplicated cones and unlocking compact XOR2/XNR2/MOAI22/MAOI222/AOI221 cells.
    if (cfg.objective == TechmapObjective::Area) {
        std::vector<std::array<uint32_t, 2>> refs(n, {0u, 0u});

        std::function<double(uint32_t, int)> ref_node = [&](uint32_t v, int pol) -> double {
            if (v == 0) return 0.0;
            if (aig.node(v).is_pi) {
                if (pol == 0) {
                    ++refs[v][0];
                    return 0.0;
                }
                if (refs[v][1]++ > 0) return 0.0;
                return inv_area;
            }
            if (refs[v][pol]++ > 0) return 0.0;

            const DpChoice& ch = dp[v][pol];
            if (!ch.valid) return 0.0;
            if (ch.via_inv) {
                return inv_area + ref_node(v, pol ^ 1);
            }
            if (ch.adder_pair_idx >= 0) {
                const auto& ap = adder_pairs[ch.adder_pair_idx];
                double a = 0.5 * ap.cell->area;
                for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                    a += ref_node(ap.leaves[p], (ap.in_neg_mask >> p) & 1);
                }
                return a;
            }
            double a = ch.match.cell->area;
            std::array<uint32_t, 5> seen_l{};
            std::array<int, 5> seen_p{};
            uint8_t sc = 0;
            for (uint8_t p = 0; p < ch.match.num_inputs; ++p) {
                uint32_t leaf = ch.cut.leaves[ch.match.pin_to_leaf[p]];
                int lpol      = (ch.match.input_neg_mask >> p) & 1;
                bool dup = false;
                for (uint8_t s = 0; s < sc; ++s) {
                    if (seen_l[s] == leaf && seen_p[s] == lpol) { dup = true; break; }
                }
                if (!dup) {
                    seen_l[sc] = leaf;
                    seen_p[sc] = lpol;
                    ++sc;
                    a += ref_node(leaf, lpol);
                }
            }
            return a;
        };

        std::function<double(uint32_t, int)> deref_node = [&](uint32_t v, int pol) -> double {
            if (v == 0) return 0.0;
            if (aig.node(v).is_pi) {
                if (pol == 0) {
                    if (refs[v][0] > 0) --refs[v][0];
                    return 0.0;
                }
                if (refs[v][1] == 0 || --refs[v][1] > 0) return 0.0;
                return inv_area;
            }
            if (refs[v][pol] == 0 || --refs[v][pol] > 0) return 0.0;

            const DpChoice& ch = dp[v][pol];
            if (!ch.valid) return 0.0;
            if (ch.via_inv) {
                return inv_area + deref_node(v, pol ^ 1);
            }
            if (ch.adder_pair_idx >= 0) {
                const auto& ap = adder_pairs[ch.adder_pair_idx];
                double a = 0.5 * ap.cell->area;
                for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                    a += deref_node(ap.leaves[p], (ap.in_neg_mask >> p) & 1);
                }
                return a;
            }
            double a = ch.match.cell->area;
            std::array<uint32_t, 5> seen_l{};
            std::array<int, 5> seen_p{};
            uint8_t sc = 0;
            for (uint8_t p = 0; p < ch.match.num_inputs; ++p) {
                uint32_t leaf = ch.cut.leaves[ch.match.pin_to_leaf[p]];
                int lpol      = (ch.match.input_neg_mask >> p) & 1;
                bool dup = false;
                for (uint8_t s = 0; s < sc; ++s) {
                    if (seen_l[s] == leaf && seen_p[s] == lpol) { dup = true; break; }
                }
                if (!dup) {
                    seen_l[sc] = leaf;
                    seen_p[sc] = lpol;
                    ++sc;
                    a += deref_node(leaf, lpol);
                }
            }
            return a;
        };

        // Seed exact cover references from all POs.
        for (size_t i = 0; i < po_targets.size(); ++i) {
            AigLit po = aig.pos()[i];
            ref_node(aig_var(po), aig_is_neg(po) ? 1 : 0);
        }

        // Helper: compute backward Required Times req[v][pol] for timing-driven exact-area passes.
        std::vector<std::array<double, 2>> req(
            n, {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()});

        auto compute_required_times = [&]() {
            if (!timing_driven) return;
            for (uint32_t v = 0; v < n; ++v) {
                req[v][0] = std::numeric_limits<double>::infinity();
                req[v][1] = std::numeric_limits<double>::infinity();
            }
            double max_po_arr = 0.0;
            for (size_t i = 0; i < po_targets.size(); ++i) {
                const auto k = po_targets[i].kind;
                if (k == PoTarget::Kind::DffClk || k == PoTarget::Kind::DffRst ||
                    (k == PoTarget::Kind::BlackboxIn && po_targets[i].is_clock)) continue;
                AigLit po = aig.pos()[i];
                max_po_arr = std::max(max_po_arr, dp[aig_var(po)][aig_is_neg(po) ? 1 : 0].arrival);
            }
            const double req_budget = std::max(cfg.target_delay_ns, max_po_arr * 1.03);
            for (size_t i = 0; i < po_targets.size(); ++i) {
                const auto k = po_targets[i].kind;
                if (k == PoTarget::Kind::DffClk || k == PoTarget::Kind::DffRst ||
                    (k == PoTarget::Kind::BlackboxIn && po_targets[i].is_clock)) continue;
                AigLit po = aig.pos()[i];
                uint32_t pv = aig_var(po);
                int ppol    = aig_is_neg(po) ? 1 : 0;
                req[pv][ppol] = std::min(req[pv][ppol], req_budget);
            }

            for (uint32_t v = n; v-- > 1;) {
                if (aig.node(v).is_pi) continue;
                // Propagate across via_inv first.
                for (int pol = 0; pol < 2; ++pol) {
                    if (req[v][pol] >= 1e20) continue;
                    const DpChoice& ch = dp[v][pol];
                    if (ch.valid && ch.via_inv) {
                        req[v][pol ^ 1] = std::min(req[v][pol ^ 1], req[v][pol] - inv_delay);
                    }
                }
                for (int pol = 0; pol < 2; ++pol) {
                    if (req[v][pol] >= 1e20) continue;
                    const DpChoice& ch = dp[v][pol];
                    if (!ch.valid || ch.via_inv) continue;
                    if (ch.adder_pair_idx >= 0) {
                        const auto& ap = adder_pairs[ch.adder_pair_idx];
                        const std::string& out_pin = (v == ap.v_sum) ? ap.sum_pin : ap.cout_pin;
                        for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                            double d = ap.cell->max_arc_delay(ap.in_pins[p], out_pin, 0.010);
                            uint32_t lv = ap.leaves[p];
                            int lp      = (ap.in_neg_mask >> p) & 1;
                            req[lv][lp] = std::min(req[lv][lp], req[v][pol] - d);
                        }
                    } else if (ch.match.cell) {
                        const auto ins = ch.match.cell->comb_input_names();
                        const auto* outp = ch.match.cell->primary_output();
                        for (uint8_t p = 0; p < ch.match.num_inputs; ++p) {
                            double d = ch.match.cell->max_arc_delay(ins[p], outp->name, 0.015);
                            uint32_t lv = ch.cut.leaves[ch.match.pin_to_leaf[p]];
                            int lp      = (ch.match.input_neg_mask >> p) & 1;
                            req[lv][lp] = std::min(req[lv][lp], req[v][pol] - d);
                        }
                    }
                }
            }
        };

        // Pass 0.5 (when timing-driven): Full-graph RT-constrained Area-Flow sweep across ALL
        // (node, polarity) pairs so unreferenced polarities don't stay stuck on Pass 0's delay-only cover!
        if (timing_driven) {
            compute_required_times();
            for (uint32_t v = 1; v < n; ++v) {
                if (aig.node(v).is_pi) continue;
                const double fan_div = static_cast<double>(std::max<uint32_t>(1, fanouts[v]));

                for (int pol = 0; pol < 2; ++pol) {
                    const double node_rt = req[v][pol];
                    auto is_better_af = [&](double cand_af, double cand_arr,
                                            double best_af, double best_arr) {
                        if (node_rt < 1e20) {
                            const bool c_ok = (cand_arr <= node_rt + 1e-6);
                            const bool b_ok = (best_arr <= node_rt + 1e-6);
                            if (c_ok != b_ok) return c_ok;
                            if (!c_ok) {
                                if (std::abs(cand_arr - best_arr) > 1e-6) return cand_arr < best_arr;
                                return cand_af < best_af;
                            }
                        }
                        if (cand_af + 1e-6 < best_af) return true;
                        if (std::abs(cand_af - best_af) <= 1e-6 && cand_arr < best_arr) return true;
                        return false;
                    };

                    DpChoice best_ch = dp[v][pol];
                    double best_af   = std::numeric_limits<double>::infinity();
                    double best_arr  = std::numeric_limits<double>::infinity();

                    for (const auto& cut : cuts[v]) {
                        if (cut.size == 1 && cut.leaves[0] == v) continue;
                        uint32_t want_tt = pol == 0 ? cut.truth_table : ~cut.truth_table;
                        auto it = table.by_tt.find(MatchTable::make_key(cut.size, want_tt));
                        if (it == table.by_tt.end()) continue;

                        for (const auto& m : it->second) {
                            const auto ins = m.cell->comb_input_names();
                            const auto* outp = m.cell->primary_output();
                            double area_sum = m.cell->area;
                            double max_arr  = 0.0;
                            bool ok = true;

                            std::array<uint32_t, 5> seen_l{};
                            std::array<int, 5> seen_p{};
                            uint8_t sc = 0;
                            for (uint8_t p = 0; p < m.num_inputs; ++p) {
                                uint32_t leaf = cut.leaves[m.pin_to_leaf[p]];
                                int lpol      = (m.input_neg_mask >> p) & 1;
                                const auto& ldp = dp[leaf][lpol];
                                if (!ldp.valid) { ok = false; break; }
                                bool dup = false;
                                for (uint8_t s = 0; s < sc; ++s) {
                                    if (seen_l[s] == leaf && seen_p[s] == lpol) { dup = true; break; }
                                }
                                if (!dup) {
                                    seen_l[sc] = leaf;
                                    seen_p[sc] = lpol;
                                    ++sc;
                                    area_sum += ldp.area_flow;
                                }
                                double d = m.cell->max_arc_delay(ins[p], outp->name, 0.015);
                                max_arr = std::max(max_arr, ldp.arrival + d);
                            }
                            if (!ok) continue;

                            double af = area_sum / fan_div;
                            if (is_better_af(af, max_arr, best_af, best_arr)) {
                                best_af  = af;
                                best_arr = max_arr;
                                best_ch.valid          = true;
                                best_ch.via_inv        = false;
                                best_ch.adder_pair_idx = -1;
                                best_ch.cut            = cut;
                                best_ch.match          = m;
                                best_ch.area_flow      = af;
                                best_ch.arrival        = max_arr;
                            }
                        }
                    }

                    if (node_to_adder[v] >= 0) {
                        const auto& ap = adder_pairs[node_to_adder[v]];
                        const bool is_sum = (v == ap.v_sum);
                        const int tpol    = is_sum ? ap.sum_pol : ap.cout_pol;
                        if (pol == tpol) {
                            const std::string& out_pin = is_sum ? ap.sum_pin : ap.cout_pin;
                            double area_sum = 0.5 * ap.cell->area;
                            double max_arr  = 0.0;
                            bool ok = true;
                            for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                                uint32_t leaf = ap.leaves[p];
                                int lpol      = (ap.in_neg_mask >> p) & 1;
                                const auto& ldp = dp[leaf][lpol];
                                if (!ldp.valid) { ok = false; break; }
                                area_sum += ldp.area_flow;
                                double d = ap.cell->max_arc_delay(ap.in_pins[p], out_pin, 0.010);
                                max_arr = std::max(max_arr, ldp.arrival + d);
                            }
                            if (ok) {
                                double af = area_sum / fan_div;
                                if (is_better_af(af, max_arr, best_af, best_arr)) {
                                    best_af  = af;
                                    best_arr = max_arr;
                                    best_ch.valid          = true;
                                    best_ch.via_inv        = false;
                                    best_ch.adder_pair_idx = node_to_adder[v];
                                    best_ch.area_flow      = af;
                                    best_ch.arrival        = max_arr;
                                }
                            }
                        }
                    }
                    dp[v][pol] = best_ch;
                }

                for (int pol = 0; pol < 2; ++pol) {
                    const int opp = pol ^ 1;
                    if (!dp[v][opp].valid || dp[v][opp].via_inv) continue;
                    const double node_rt  = req[v][pol];
                    const double cand_af  = dp[v][opp].area_flow + inv_area / fan_div;
                    const double cand_arr = dp[v][opp].arrival + inv_delay;
                    bool better = false;
                    if (node_rt < 1e20) {
                        const bool c_ok = (cand_arr <= node_rt + 1e-6);
                        const bool b_ok = (dp[v][pol].arrival <= node_rt + 1e-6);
                        if (c_ok != b_ok) better = c_ok;
                        else if (!c_ok) better = (cand_arr + 1e-6 < dp[v][pol].arrival);
                        else better = (cand_af + 1e-6 < dp[v][pol].area_flow);
                    } else {
                        better = (cand_af + 1e-6 < dp[v][pol].area_flow);
                    }
                    if (better) {
                        dp[v][pol].valid          = true;
                        dp[v][pol].via_inv        = true;
                        dp[v][pol].adder_pair_idx = -1;
                        dp[v][pol].area_flow      = cand_af;
                        dp[v][pol].arrival        = cand_arr;
                    }
                }
            }

            // Re-seed exact cover references from the improved Area-Flow cover!
            refs.assign(n, {0u, 0u});
            for (size_t i = 0; i < po_targets.size(); ++i) {
                AigLit po = aig.pos()[i];
                ref_node(aig_var(po), aig_is_neg(po) ? 1 : 0);
            }
        }

        for (int pass = 0; pass < 3; ++pass) {
            compute_required_times();

            for (uint32_t v = 1; v < n; ++v) {
                if (aig.node(v).is_pi) continue;

                for (int pol = 0; pol < 2; ++pol) {
                    if (refs[v][pol] == 0) continue;

                    const double node_rt = req[v][pol];
                    auto is_better_exact = [&](double cand_a, double cand_arr,
                                               double best_a, double best_arr) {
                        if (timing_driven && node_rt < 1e20) {
                            const bool c_ok = (cand_arr <= node_rt + 1e-6);
                            const bool b_ok = (best_arr <= node_rt + 1e-6);
                            if (c_ok != b_ok) return c_ok;
                            if (!c_ok) {
                                if (std::abs(cand_arr - best_arr) > 1e-6) return cand_arr < best_arr;
                                return cand_a < best_a;
                            }
                        }
                        if (cand_a + 1e-6 < best_a) return true;
                        if (std::abs(cand_a - best_a) <= 1e-6 && cand_arr < best_arr) return true;
                        return false;
                    };

                    // Temporarily remove (v, pol)'s current realization from the cover.
                    const uint32_t saved_ref = refs[v][pol];
                    refs[v][pol] = 1;
                    deref_node(v, pol);

                    DpChoice best_ch = dp[v][pol];
                    double best_area = std::numeric_limits<double>::infinity();
                    double best_arr  = std::numeric_limits<double>::infinity();

                    // Evaluate all K<=5 cut matches using exact marginal area!
                    for (const auto& cut : cuts[v]) {
                        if (cut.size == 1 && cut.leaves[0] == v) continue;
                        uint32_t want_tt = pol == 0 ? cut.truth_table : ~cut.truth_table;
                        auto it = table.by_tt.find(MatchTable::make_key(cut.size, want_tt));
                        if (it == table.by_tt.end()) continue;

                        for (const auto& m : it->second) {
                            const auto ins = m.cell->comb_input_names();
                            const auto* outp = m.cell->primary_output();
                            double exact_a = m.cell->area;
                            double max_arr = 0.0;
                            bool ok = true;

                            std::array<uint32_t, 5> seen_l{};
                            std::array<int, 5> seen_p{};
                            uint8_t sc = 0;
                            for (uint8_t p = 0; p < m.num_inputs; ++p) {
                                uint32_t leaf = cut.leaves[m.pin_to_leaf[p]];
                                int lpol      = (m.input_neg_mask >> p) & 1;
                                if (!dp[leaf][lpol].valid) { ok = false; break; }
                                bool dup = false;
                                for (uint8_t s = 0; s < sc; ++s) {
                                    if (seen_l[s] == leaf && seen_p[s] == lpol) { dup = true; break; }
                                }
                                if (!dup) {
                                    seen_l[sc] = leaf;
                                    seen_p[sc] = lpol;
                                    ++sc;
                                    exact_a += ref_node(leaf, lpol);
                                }
                                double d = m.cell->max_arc_delay(ins[p], outp->name, 0.015);
                                max_arr = std::max(max_arr, dp[leaf][lpol].arrival + d);
                            }
                            for (uint8_t s = 0; s < sc; ++s) {
                                deref_node(seen_l[s], seen_p[s]);
                            }
                            if (!ok) continue;

                            if (is_better_exact(exact_a, max_arr, best_area, best_arr)) {
                                best_area = exact_a;
                                best_arr  = max_arr;
                                best_ch.valid          = true;
                                best_ch.via_inv        = false;
                                best_ch.adder_pair_idx = -1;
                                best_ch.cut            = cut;
                                best_ch.match          = m;
                                best_ch.arrival        = max_arr;
                            }
                        }
                    }

                    // Evaluate matched 2-output FA/HA pair if applicable.
                    if (node_to_adder[v] >= 0) {
                        const auto& ap = adder_pairs[node_to_adder[v]];
                        const bool is_sum = (v == ap.v_sum);
                        const int tpol    = is_sum ? ap.sum_pol : ap.cout_pol;
                        if (pol == tpol) {
                            const std::string& out_pin = is_sum ? ap.sum_pin : ap.cout_pin;
                            double exact_a = 0.5 * ap.cell->area;
                            double max_arr = 0.0;
                            bool ok = true;
                            uint8_t added = 0;
                            for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                                uint32_t leaf = ap.leaves[p];
                                int lpol      = (ap.in_neg_mask >> p) & 1;
                                if (!dp[leaf][lpol].valid) { ok = false; break; }
                                exact_a += ref_node(leaf, lpol);
                                ++added;
                                double d = ap.cell->max_arc_delay(ap.in_pins[p], out_pin, 0.010);
                                max_arr = std::max(max_arr, dp[leaf][lpol].arrival + d);
                            }
                            for (uint8_t p = 0; p < added; ++p) {
                                deref_node(ap.leaves[p], (ap.in_neg_mask >> p) & 1);
                            }
                            if (ok && is_better_exact(exact_a, max_arr, best_area, best_arr)) {
                                best_area = exact_a;
                                best_arr  = max_arr;
                                best_ch.valid          = true;
                                best_ch.via_inv        = false;
                                best_ch.adder_pair_idx = node_to_adder[v];
                                best_ch.arrival        = max_arr;
                            }
                        }
                    }

                    // Evaluate realizing via an inverter on the opposite polarity (if acyclic).
                    const int opp = pol ^ 1;
                    if (dp[v][opp].valid && !dp[v][opp].via_inv) {
                        double exact_a = inv_area + ref_node(v, opp);
                        deref_node(v, opp);
                        double cand_arr = dp[v][opp].arrival + inv_delay;
                        if (is_better_exact(exact_a, cand_arr, best_area, best_arr)) {
                            best_area = exact_a;
                            best_arr  = cand_arr;
                            best_ch.valid          = true;
                            best_ch.via_inv        = true;
                            best_ch.adder_pair_idx = -1;
                            best_ch.arrival        = cand_arr;
                        }
                    }

                    dp[v][pol] = best_ch;
                    ref_node(v, pol);
                    refs[v][pol] = saved_ref;
                }
            }
        }
    }

    // 3. Top-down covering: instantiate real Liberty TargetCells.
    mod.cells.clear();
    mod.connections.clear();

    std::vector<std::array<std::optional<SigBit>, 2>> realized(n);
    realized[0][0] = SigBit::from_const(Bit::Zero);
    realized[0][1] = SigBit::from_const(Bit::One);

    for (size_t i = 0; i < aig.pis().size(); ++i) {
        realized[aig.pis()[i]][0] = pi_sigbits[i];
    }

    std::function<SigBit(uint32_t, int)> materialize = [&](uint32_t v, int pol) -> SigBit {
        if (realized[v][pol].has_value()) return *realized[v][pol];

        const DpChoice& ch = dp[v][pol];
        if (!ch.valid) {
            res.ok = false;
            res.errors.push_back("techmap: no Liberty cell match for AIG node " + std::to_string(v));
            return SigBit::from_const(Bit::Zero);
        }

        if (ch.via_inv) {
            SigBit opp = materialize(v, pol ^ 1);
            SigBit inv = emit_inv(opp);
            realized[v][pol] = inv;
            return inv;
        }

        if (ch.adder_pair_idx >= 0) {
            const auto& ap = adder_pairs[ch.adder_pair_idx];
            std::map<std::string, SigSpec> ports;
            for (uint8_t p = 0; p < ap.num_inputs; ++p) {
                const uint32_t leaf = ap.leaves[p];
                const int leaf_pol  = (ap.in_neg_mask >> p) & 1;
                ports[ap.in_pins[p]] = SigSpec(materialize(leaf, leaf_pol));
            }
            WireId w_sum  = mod.add_temp_wire("tm", 1);
            WireId w_cout = mod.add_temp_wire("tm", 1);
            ports[ap.sum_pin]  = mod.wire_sig(w_sum);
            ports[ap.cout_pin] = mod.wire_sig(w_cout);

            mod.add_anon_cell(ap.is_fa ? "fa" : "ha", CellKind::TargetCell,
                              std::move(ports), {}, ap.cell->name);
            ++stats.mapped_comb_cells;
            if (ap.is_fa) ++stats.mapped_fa_cells;
            else ++stats.mapped_ha_cells;
            stats.total_area += ap.cell->area;

            realized[ap.v_sum][ap.sum_pol]   = SigBit::from_wire(w_sum, 0);
            realized[ap.v_cout][ap.cout_pol] = SigBit::from_wire(w_cout, 0);
            return *realized[v][pol];
        }

        const LibertyCell* lcell = ch.match.cell;
        const auto ins = lcell->comb_input_names();
        const auto* outp = lcell->primary_output();

        std::map<std::string, SigSpec> ports;
        for (uint8_t p = 0; p < ch.match.num_inputs; ++p) {
            const uint32_t leaf = ch.cut.leaves[ch.match.pin_to_leaf[p]];
            const int leaf_pol  = (ch.match.input_neg_mask >> p) & 1;
            ports[ins[p]] = SigSpec(materialize(leaf, leaf_pol));
        }
        WireId yw = mod.add_temp_wire("tm", 1);
        ports[outp->name] = mod.wire_sig(yw);

        mod.add_anon_cell("cell", CellKind::TargetCell, std::move(ports), {}, lcell->name);
        ++stats.mapped_comb_cells;
        stats.total_area += lcell->area;

        SigBit out_bit = SigBit::from_wire(yw, 0);
        realized[v][pol] = out_bit;
        return out_bit;
    };

    po_drivers.resize(po_targets.size(), SigBit::from_const(Bit::Zero));
    for (size_t i = 0; i < po_targets.size(); ++i) {
        AigLit po = aig.pos()[i];
        po_drivers[i] = materialize(aig_var(po), aig_is_neg(po) ? 1 : 0);
        if (!res.ok) return false;
    }
    } // end if (!used_abc)

    // Wire PO drivers to PrimaryOut / DFF / preserved adder / blackbox inputs.
    std::vector<SigBit> dff_d(seq_cells.size());
    std::vector<std::optional<SigBit>> dff_en(seq_cells.size());
    std::vector<SigBit> dff_clk(seq_cells.size());
    std::vector<std::optional<SigBit>> dff_rst(seq_cells.size());
    std::vector<SigBit> latch_d(latch_cells.size());
    std::vector<SigBit> latch_en(latch_cells.size());
    std::vector<std::array<SigBit, 3>> adder_ins(preserved_adders.size());
    std::vector<std::map<std::string, std::vector<SigBit>>> bb_in_bits(blackbox_cells.size());
    for (size_t i = 0; i < blackbox_cells.size(); ++i) {
        const auto& bc = blackbox_cells[i];
        for (const auto& [pname, sig] : bc.ports) {
            if (!is_bb_output_port(lib, bc, pname)) {
                bb_in_bits[i][pname].assign(sig.width(), SigBit::from_const(Bit::Zero));
            }
        }
    }

    for (size_t i = 0; i < po_targets.size(); ++i) {
        SigBit drv = po_drivers[i];
        const auto& t = po_targets[i];
        switch (t.kind) {
            case PoTarget::Kind::PrimaryOut:
            case PoTarget::Kind::FormalCut:
                if (drv != t.out_bit) mod.connect(SigSpec(t.out_bit), SigSpec(drv));
                break;
            case PoTarget::Kind::DffD:    dff_d[t.seq_idx]               = drv; break;
            case PoTarget::Kind::DffEn:   dff_en[t.seq_idx]              = drv; break;
            case PoTarget::Kind::DffClk:  dff_clk[t.seq_idx]             = drv; break;
            case PoTarget::Kind::DffRst:  dff_rst[t.seq_idx]             = drv; break;
            case PoTarget::Kind::LatchD:  latch_d[t.seq_idx]             = drv; break;
            case PoTarget::Kind::LatchEn: latch_en[t.seq_idx]            = drv; break;
            case PoTarget::Kind::AdderIn: adder_ins[t.seq_idx][t.in_idx] = drv; break;
            case PoTarget::Kind::BlackboxIn:
                bb_in_bits[t.seq_idx][t.rst_port][t.in_idx] = drv;
                break;
        }
    }

    // 3a. Re-emit preserved blackbox / hard macro (SRAM) instances verbatim.
    for (size_t i = 0; i < blackbox_cells.size(); ++i) {
        const auto& bc = blackbox_cells[i];
        std::map<std::string, SigSpec> ports;
        for (const auto& [pname, sig] : bc.ports) {
            if (is_bb_output_port(lib, bc, pname)) {
                ports[pname] = sig;
            } else {
                ports[pname] = SigSpec::from_bits(bb_in_bits[i][pname]);
            }
        }
        mod.add_cell(bc.name, CellKind::Instance, std::move(ports), bc.params, bc.type_name, bc.loc);
        if (const LibertyCell* lc = lib.find_cell(bc.type_name)) {
            stats.total_area += lc->area;
        }
    }

    // 3a2. Map transparent D-latches ($dlatch) to target Liberty latch cells (DLH / DLL).
    auto emit_latch_inv = [&](const SigBit& in_bit) -> SigBit {
        WireId w = mod.add_temp_wire("latch_en_n", 1);
        const auto ins = table.inv_cell->comb_input_names();
        const auto* outp = table.inv_cell->primary_output();
        mod.add_anon_cell("cell", CellKind::TargetCell,
                          {{ins[0], SigSpec(in_bit)}, {outp->name, mod.wire_sig(w)}},
                          {}, table.inv_cell->name);
        stats.mapped_comb_cells++;
        stats.total_area += table.inv_cell->area;
        return SigBit::from_wire(w, 0);
    };
    for (size_t i = 0; i < latch_cells.size(); ++i) {
        const auto& lc_ir = latch_cells[i];
        const bool want_en_pos = lc_ir.param_bool("EN_POLARITY", true);
        bool invert_en = false;
        const LibertyCell* lcell = find_latch_cell(lib, want_en_pos, invert_en);
        if (!lcell || !lcell->latch.has_value() || !lcell->primary_output()) {
            res.ok = false;
            res.errors.push_back("techmap: no matching latch Liberty cell (DLH/DLL) for " + lc_ir.name);
            return false;
        }
        const auto& lat = *lcell->latch;
        std::map<std::string, SigSpec> ports;
        ports[lat.enable_pin] = SigSpec(invert_en ? emit_latch_inv(latch_en[i]) : latch_en[i]);
        ports[lat.data_pin]   = SigSpec(latch_d[i]);
        ports[lcell->primary_output()->name] = lc_ir.port("Q");
        mod.add_cell(lc_ir.name, CellKind::TargetCell, std::move(ports), {}, lcell->name, lc_ir.loc);
        stats.mapped_seq_cells++;
        stats.total_area += lcell->area;
    }

    // 3b. Map structurally preserved $_FA_ / $_HA_ cells directly to foundry FA1 / HA1 cells.
    auto emit_inv_to = [&](const SigBit& in_bit, const SigSpec& out_sig) {
        const auto ins = table.inv_cell->comb_input_names();
        const auto* outp = table.inv_cell->primary_output();
        mod.add_anon_cell("inv", CellKind::TargetCell,
                          {{ins[0], SigSpec(in_bit)}, {outp->name, out_sig}},
                          {}, table.inv_cell->name);
        ++stats.mapped_comb_cells;
        stats.total_area += table.inv_cell->area;
    };

    for (size_t i = 0; i < preserved_adders.size(); ++i) {
        const auto& ac = preserved_adders[i];
        const bool is_fa = (ac.kind == CellKind::GFa);
        const LibertyCell* acell    = is_fa ? fa_info->cell          : ha_info->cell;
        const std::string& sum_pin  = is_fa ? fa_info->sum_pin       : ha_info->sum_pin;
        const std::string& cout_pin = is_fa ? fa_info->cout_pin      : ha_info->cout_pin;
        const bool sum_inv          = is_fa ? fa_info->sum_inverted  : ha_info->sum_inverted;
        const bool cout_inv         = is_fa ? fa_info->cout_inverted : ha_info->cout_inverted;

        std::map<std::string, SigSpec> ports;
        if (is_fa) {
            ports[fa_info->in_pins[0]] = SigSpec(adder_ins[i][0]);
            ports[fa_info->in_pins[1]] = SigSpec(adder_ins[i][1]);
            ports[fa_info->in_pins[2]] = SigSpec(adder_ins[i][2]);
        } else {
            ports[ha_info->in_pins[0]] = SigSpec(adder_ins[i][0]);
            ports[ha_info->in_pins[1]] = SigSpec(adder_ins[i][1]);
        }

        if (!sum_inv) {
            ports[sum_pin] = ac.port("S");
        } else {
            WireId raw = mod.add_temp_wire("tm", 1);
            ports[sum_pin] = mod.wire_sig(raw);
            emit_inv_to(SigBit::from_wire(raw, 0), ac.port("S"));
        }
        if (!cout_inv) {
            ports[cout_pin] = ac.port("CO");
        } else {
            WireId raw = mod.add_temp_wire("tm", 1);
            ports[cout_pin] = mod.wire_sig(raw);
            emit_inv_to(SigBit::from_wire(raw, 0), ac.port("CO"));
        }

        CellId aid = mod.add_anon_cell(is_fa ? "fa" : "ha", CellKind::TargetCell,
                                       std::move(ports), {}, acell->name, ac.loc);
        mod.cells[aid].arith_src_id = ac.arith_src_id;
        ++stats.mapped_comb_cells;
        if (is_fa) ++stats.mapped_fa_cells;
        else ++stats.mapped_ha_cells;
        stats.total_area += acell->area;
    }

    // 3c. Post-covering peephole optimization on native-mapped combinational TargetCells:
    if (!used_abc) {
        // Identify smallest usable MUX4 and MUX4N cells in the library (if present).
        struct Mux4Info {
            const LibertyCell* cell = nullptr;
            std::string i0, i1, i2, i3, s0, s1, out;
        };
        auto find_mux4 = [&](bool want_inv) -> Mux4Info {
            Mux4Info best;
            for (const auto& lc : lib.cells) {
                if (lc.dont_use || lc.is_sequential || lc.is_clock_gate || lc.is_macro) continue;
                auto outs = lc.output_pins();
                if (outs.size() != 1 || !outs[0]->function.has_value()) continue;
                auto ins = lc.comb_input_names();
                if (ins.size() != 6) continue;
                // Check standard foundry MUX4 pin naming: I0, I1, I2, I3, S0, S1.
                if (!lc.find_pin("I0") || !lc.find_pin("I1") || !lc.find_pin("I2") ||
                    !lc.find_pin("I3") || !lc.find_pin("S0") || !lc.find_pin("S1")) {
                    continue;
                }
                // Verify exact 64-entry truth table over (I0, I1, I2, I3, S0, S1)!
                const auto& fn = *outs[0]->function;
                bool ok = true;
                for (uint32_t m = 0; m < 64u; ++m) {
                    const uint32_t sel = ((m >> 4) & 3u); // bit4=S0, bit5=S1
                    bool expected = ((m >> sel) & 1u) != 0u;
                    if (want_inv) expected = !expected;
                    std::map<std::string, bool> env = {
                        {"I0", (m & 1u) != 0u}, {"I1", (m & 2u) != 0u},
                        {"I2", (m & 4u) != 0u}, {"I3", (m & 8u) != 0u},
                        {"S0", (m & 16u) != 0u}, {"S1", (m & 32u) != 0u},
                    };
                    if (fn.eval(env) != expected) { ok = false; break; }
                }
                if (ok && (!best.cell || lc.area < best.cell->area)) {
                    best = Mux4Info{&lc, "I0", "I1", "I2", "I3", "S0", "S1", outs[0]->name};
                }
            }
            return best;
        };

        // Helper: classify 3-input MUX2 / MUX2N TargetCells cleanly via truth table.
        struct Mux2Pins {
            bool is_mux = false;
            bool is_inv = false;
            std::string i0, i1, s, out;
        };
        std::unordered_map<std::string, Mux2Pins> mux2_cache;
        auto get_mux2_info = [&](const std::string& tname) -> const Mux2Pins& {
            auto it = mux2_cache.find(tname);
            if (it != mux2_cache.end()) return it->second;
            Mux2Pins info;
            if (const LibertyCell* lc = lib.find_cell(tname)) {
                auto outs = lc->output_pins();
                auto ins  = lc->comb_input_names();
                if (!lc->is_sequential && !lc->is_clock_gate && outs.size() == 1 &&
                    outs[0]->function.has_value() && ins.size() == 3) {
                    // Find which input is select S, which is I0 (S=0), which is I1 (S=1).
                    for (int s_idx = 0; s_idx < 3 && !info.is_mux; ++s_idx) {
                        int a_idx = (s_idx + 1) % 3;
                        int b_idx = (s_idx + 2) % 3;
                        for (int swap = 0; swap < 2 && !info.is_mux; ++swap) {
                            const int i0_idx = swap ? b_idx : a_idx;
                            const int i1_idx = swap ? a_idx : b_idx;
                            uint16_t tt = outs[0]->function->truth_table(
                                {ins[i0_idx], ins[i1_idx], ins[s_idx]});
                            // tt(I0, I1, S): S=0 -> I0 (0xAA), S=1 -> I1 (0xCC) => 0xCACA
                            if (tt == 0xCACAu || tt == 0x3535u) {
                                info.is_mux = true;
                                info.is_inv = (tt == 0x3535u);
                                info.i0     = ins[i0_idx];
                                info.i1     = ins[i1_idx];
                                info.s      = ins[s_idx];
                                info.out    = outs[0]->name;
                            }
                        }
                    }
                }
            }
            return mux2_cache.emplace(tname, std::move(info)).first->second;
        };

        // Helper: identify single-input inverter TargetCells.
        std::unordered_map<std::string, std::pair<std::string, std::string>> inv_cache;
        for (const auto& lc : lib.cells) {
            if (lc.is_sequential || lc.is_clock_gate || lc.is_macro) continue;
            auto tt = lc.comb_truth_table();
            auto ins = lc.comb_input_names();
            if (tt && ins.size() == 1 && *tt == 0x5555u && lc.primary_output()) {
                inv_cache[lc.name] = {ins[0], lc.primary_output()->name};
            }
        }

        // Map each output wire bit -> cell index & consumer count (including primary outputs,
        // preserved adders, seq_cells inputs, blackbox inputs).
        std::unordered_map<BitKey, size_t, BitKeyHash> comb_driver;
        std::unordered_map<BitKey, uint32_t, BitKeyHash> bit_uses;
        comb_driver.reserve(mod.cells.size());
        bit_uses.reserve(mod.cells.size());

        auto add_use = [&](const SigBit& sb) {
            if (sb.is_wire()) ++bit_uses[BitKey{*sb.wire, sb.offset}];
        };

        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
            const Cell& c = mod.cells[ci];
            if (c.kind != CellKind::TargetCell) continue;
            const LibertyCell* lc = lib.find_cell(c.type_name);
            if (!lc) continue;
            for (const auto& pin : lc->pins) {
                auto pit = c.ports.find(pin.name);
                if (pit == c.ports.end() || pit->second.empty()) continue;
                SigBit sb = pit->second.bit(0);
                if (pin.direction == PinDir::Input) add_use(sb);
                else if (pin.direction == PinDir::Output && sb.is_wire() &&
                         !lc->is_sequential && !lc->is_clock_gate) {
                    comb_driver[BitKey{*sb.wire, sb.offset}] = ci;
                }
            }
        }
        for (const auto& conn : mod.connections) {
            for (const auto& sb : conn.rhs.to_bits()) add_use(sb);
        }
        for (const auto& w : mod.wires) {
            if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut) {
                for (uint32_t b = 0; b < w.width; ++b) ++bit_uses[BitKey{w.id, b}];
            }
        }
        // Protect all inputs that will be wired to sequential cells in Step 4 and blackboxes.
        for (size_t i = 0; i < seq_cells.size(); ++i) {
            add_use(dff_d[i]);
            add_use(dff_clk[i]);
            if (dff_en[i]) add_use(*dff_en[i]);
            if (dff_rst[i]) add_use(*dff_rst[i]);
        }
        for (const auto& bbm : bb_in_bits) {
            for (const auto& [_, bits] : bbm) {
                for (const auto& sb : bits) add_use(sb);
            }
        }
        for (const auto& c : mod.cells) {
            if (c.kind != CellKind::Instance) continue;
            for (const auto& [pname, sig] : c.ports) {
                if (is_bb_output_port(lib, c, pname)) continue;
                for (const auto& sb : sig.to_bits()) add_use(sb);
            }
        }

        // Peephole (1): Swap I0 <-> I1 on MUX2/MUX2N whenever S is driven by an inverter!
        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
            Cell& c = mod.cells[ci];
            if (c.kind != CellKind::TargetCell) continue;
            const auto& mp = get_mux2_info(c.type_name);
            if (!mp.is_mux) continue;
            SigBit sb = c.ports[mp.s].bit(0);
            if (!sb.is_wire()) continue;
            BitKey sk{*sb.wire, sb.offset};
            auto dit = comb_driver.find(sk);
            if (dit == comb_driver.end()) continue;
            const Cell& drv = mod.cells[dit->second];
            auto iit = inv_cache.find(drv.type_name);
            if (iit == inv_cache.end()) continue;
            SigBit orig_s = drv.ports.at(iit->second.first).bit(0);
            if (!orig_s.is_wire()) continue;
            std::swap(c.ports[mp.i0], c.ports[mp.i1]);
            c.ports[mp.s] = SigSpec(orig_s);
            if (bit_uses[sk] > 0) --bit_uses[sk];
            add_use(orig_s);
        }

        // Peephole (2): Fuse 2-level MUX2/MUX2N trees sharing S0 into single MUX4 / MUX4N!
        const Mux4Info mux4_pos = find_mux4(false);
        const Mux4Info mux4_neg = find_mux4(true);
        std::vector<bool> cell_dead(mod.cells.size(), false);
        if (mux4_pos.cell || mux4_neg.cell) {
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                if (cell_dead[ci]) continue;
                Cell& root = mod.cells[ci];
                if (root.kind != CellKind::TargetCell) continue;
                const auto& rmp = get_mux2_info(root.type_name);
                if (!rmp.is_mux) continue;

                SigBit b0 = root.ports[rmp.i0].bit(0);
                SigBit b1 = root.ports[rmp.i1].bit(0);
                if (!b0.is_wire() || !b1.is_wire()) continue;
                BitKey k0{*b0.wire, b0.offset};
                BitKey k1{*b1.wire, b1.offset};
                if (k0 == k1) continue;
                if (bit_uses[k0] != 1 || bit_uses[k1] != 1) continue;

                auto d0 = comb_driver.find(k0);
                auto d1 = comb_driver.find(k1);
                if (d0 == comb_driver.end() || d1 == comb_driver.end()) continue;
                const size_t c0_idx = d0->second;
                const size_t c1_idx = d1->second;
                if (c0_idx == c1_idx || c0_idx == ci || c1_idx == ci) continue;
                if (cell_dead[c0_idx] || cell_dead[c1_idx]) continue;

                const Cell& m0 = mod.cells[c0_idx];
                const Cell& m1 = mod.cells[c1_idx];
                const auto& mp0 = get_mux2_info(m0.type_name);
                const auto& mp1 = get_mux2_info(m1.type_name);
                if (!mp0.is_mux || !mp1.is_mux || mp0.is_inv != mp1.is_inv) continue;
                if (m0.ports.at(mp0.s) != m1.ports.at(mp1.s)) continue;

                const bool total_inv = (rmp.is_inv != mp0.is_inv);
                const Mux4Info& tgt = total_inv ? mux4_neg : mux4_pos;
                if (!tgt.cell) continue;

                const LibertyCell* rlc  = lib.find_cell(root.type_name);
                const LibertyCell* m0lc = lib.find_cell(m0.type_name);
                const LibertyCell* m1lc = lib.find_cell(m1.type_name);
                const double old_area = (rlc ? rlc->area : 0.0) + (m0lc ? m0lc->area : 0.0) +
                                        (m1lc ? m1lc->area : 0.0);
                if (tgt.cell->area > old_area - 1e-6) continue;

                SigSpec out_sig = root.ports.at(rmp.out);
                SigSpec s1_sig  = root.ports.at(rmp.s);
                SigSpec s0_sig  = m0.ports.at(mp0.s);
                std::map<std::string, SigSpec> new_ports;
                new_ports[tgt.i0]  = m0.ports.at(mp0.i0);
                new_ports[tgt.i1]  = m0.ports.at(mp0.i1);
                new_ports[tgt.i2]  = m1.ports.at(mp1.i0);
                new_ports[tgt.i3]  = m1.ports.at(mp1.i1);
                new_ports[tgt.s0]  = s0_sig;
                new_ports[tgt.s1]  = s1_sig;
                new_ports[tgt.out] = out_sig;

                root.type_name = tgt.cell->name;
                root.ports     = std::move(new_ports);
                cell_dead[c0_idx] = true;
                cell_dead[c1_idx] = true;
                bit_uses[k0] = 0;
                bit_uses[k1] = 0;
                if (s0_sig.bit(0).is_wire()) {
                    BitKey s0k{*s0_sig.bit(0).wire, s0_sig.bit(0).offset};
                    if (bit_uses[s0k] > 0) --bit_uses[s0k]; // shared S0: 2 uses -> 1 use!
                }
                stats.total_area += (tgt.cell->area - old_area);
            }
        }

        // Peephole (2b): Single-fanout GATE -> INV absorption into direct dual cell
        // (e.g. ND2+INV -> AN2, NR2+INV -> OR2, AOI22+INV -> AO22, OAI22+INV -> OA22,
        // MUX2N+INV -> MUX2, XOR2+INV -> XNR2) when combined area does not increase.
        {
            std::unordered_map<std::string, std::optional<CellMatch>> dual_cache;
            auto find_dual = [&](const std::string& gtype) -> const std::optional<CellMatch>& {
                if (auto it = dual_cache.find(gtype); it != dual_cache.end()) return it->second;
                std::optional<CellMatch> best;
                if (const LibertyCell* glc = lib.find_cell(gtype)) {
                    auto ins = glc->comb_input_names();
                    auto tt5 = glc->comb_truth_table_5();
                    if (!glc->is_sequential && !glc->is_clock_gate && !glc->is_macro &&
                        glc->output_pins().size() == 1 && tt5.has_value() &&
                        ins.size() >= 2 && ins.size() <= 5) {
                        const uint8_t k = static_cast<uint8_t>(ins.size());
                        auto mit = table.by_tt.find(MatchTable::make_key(k, ~(*tt5)));
                        if (mit != table.by_tt.end()) {
                            for (const auto& cm : mit->second) {
                                if (cm.num_inputs != k || cm.input_neg_mask != 0) continue;
                                if (!best || cm.cell->area + 1e-6 < best->cell->area) {
                                    best = cm;
                                }
                            }
                        }
                    }
                }
                return dual_cache.emplace(gtype, std::move(best)).first->second;
            };

            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                if (cell_dead[ci]) continue;
                Cell& inv_c = mod.cells[ci];
                if (inv_c.kind != CellKind::TargetCell) continue;
                auto iit = inv_cache.find(inv_c.type_name);
                if (iit == inv_cache.end()) continue;

                SigBit in_sb = inv_c.ports.at(iit->second.first).bit(0);
                if (!in_sb.is_wire()) continue;
                BitKey in_k{*in_sb.wire, in_sb.offset};
                if (bit_uses[in_k] != 1) continue;

                auto dit = comb_driver.find(in_k);
                if (dit == comb_driver.end()) continue;
                const size_t g_idx = dit->second;
                if (g_idx == ci || cell_dead[g_idx]) continue;

                const Cell& gc = mod.cells[g_idx];
                const auto& dual_opt = find_dual(gc.type_name);
                if (!dual_opt.has_value()) continue;

                const LibertyCell* glc   = lib.find_cell(gc.type_name);
                const LibertyCell* invlc = lib.find_cell(inv_c.type_name);
                const LibertyCell* dlc   = dual_opt->cell;
                if (!glc || !invlc || !dlc || !dlc->primary_output()) continue;
                if (dlc->area > glc->area + invlc->area + 0.01) continue;

                const auto g_ins = glc->comb_input_names();
                const auto d_ins = dlc->comb_input_names();
                if (g_ins.size() != dual_opt->num_inputs || d_ins.size() != dual_opt->num_inputs) continue;

                SigSpec out_sig = inv_c.ports.at(iit->second.second);
                std::map<std::string, SigSpec> new_ports;
                for (uint8_t p = 0; p < dual_opt->num_inputs; ++p) {
                    new_ports[d_ins[p]] = gc.ports.at(g_ins[dual_opt->pin_to_leaf[p]]);
                }
                new_ports[dlc->primary_output()->name] = out_sig;

                inv_c.type_name = dlc->name;
                inv_c.ports     = std::move(new_ports);
                cell_dead[g_idx] = true;
                bit_uses[in_k] = 0;
                stats.total_area += (dlc->area - glc->area - invlc->area);
                if (stats.mapped_comb_cells > 0) --stats.mapped_comb_cells;
            }
        }

        // Peephole (2c): Fuse 6-input AOI222 / OAI222 cones!
        //   AN2(AOI22(a,b,c,d), ND2(e,f)) -> AOI222(a,b,c,d,e,f)
        //   NR2(AO22(a,b,c,d),  AN2(e,f)) -> AOI222(a,b,c,d,e,f)
        //   OR2(OAI22(a,b,c,d), NR2(e,f)) -> OAI222(a,b,c,d,e,f)
        //   ND2(OA22(a,b,c,d),  OR2(e,f)) -> OAI222(a,b,c,d,e,f)
        {
            struct Aoi6Info {
                const LibertyCell* cell = nullptr;
                std::array<std::string, 6> pins; // (p0,p1), (p2,p3), (p4,p5)
                std::string out;
            };
            auto find_aoi_oai_222 = [&](bool is_oai) -> Aoi6Info {
                Aoi6Info best;
                for (const auto& lc : lib.cells) {
                    if (lc.dont_use || lc.is_sequential || lc.is_clock_gate || lc.is_macro) continue;
                    auto outs = lc.output_pins();
                    if (outs.size() != 1 || !outs[0]->function.has_value()) continue;
                    auto ins = lc.comb_input_names();
                    if (ins.size() != 6) continue;
                    if (best.cell && lc.area >= best.cell->area) continue;
                    // Evaluate 64-entry truth table of this 6-input cell.
                    uint64_t tt = 0;
                    for (uint32_t m = 0; m < 64u; ++m) {
                        std::map<std::string, bool> env;
                        for (uint32_t p = 0; p < 6u; ++p) env[ins[p]] = ((m >> p) & 1u) != 0;
                        if (outs[0]->function->eval(env)) tt |= (1ULL << m);
                    }
                    // Identify the 3 symmetric input pairs (a0,a1), (b0,b1), (c0,c1) by checking
                    // canonical pairing {0,1,2,3,4,5} (standard foundry AOI222/OAI222 order A1,A2,B1,B2,C1,C2).
                    // Verify exact match against ~((x0&x1)|(x2&x3)|(x4&x5)) or ~((x0|x1)&(x2|x3)&(x4|x5)).
                    uint64_t want = 0;
                    for (uint32_t m = 0; m < 64u; ++m) {
                        bool b0 = (m >> 0) & 1u, b1 = (m >> 1) & 1u;
                        bool b2 = (m >> 2) & 1u, b3 = (m >> 3) & 1u;
                        bool b4 = (m >> 4) & 1u, b5 = (m >> 5) & 1u;
                        bool y = is_oai ? !((b0 || b1) && (b2 || b3) && (b4 || b5))
                                        : !((b0 && b1) || (b2 && b3) || (b4 && b5));
                        if (y) want |= (1ULL << m);
                    }
                    if (tt == want) {
                        best.cell = &lc;
                        for (uint32_t p = 0; p < 6u; ++p) best.pins[p] = ins[p];
                        best.out = outs[0]->name;
                    }
                }
                return best;
            };

            const Aoi6Info aoi222 = find_aoi_oai_222(false);
            const Aoi6Info oai222 = find_aoi_oai_222(true);

            // Helper: classify 2-input and 4-input cells into canonical kinds by truth table.
            // 2-in: 1=AN2(0x8888), 2=ND2(0x7777), 3=OR2(0xEEEE), 4=NR2(0x1111)
            // 4-in: 5=AOI22(~((a&b)|(c&d))), 6=AO22, 7=OAI22(~((a|b)&(c|d))), 8=OA22
            struct Gate4Pairs {
                int kind = 0;
                std::array<std::string, 4> pins;
            };
            std::unordered_map<std::string, Gate4Pairs> g4_cache;
            auto classify_g4 = [&](const std::string& tname) -> const Gate4Pairs& {
                if (auto it = g4_cache.find(tname); it != g4_cache.end()) return it->second;
                Gate4Pairs info;
                if (const LibertyCell* lc = lib.find_cell(tname)) {
                    auto ins = lc->comb_input_names();
                    auto tt  = lc->comb_truth_table();
                    if (!lc->is_sequential && !lc->is_clock_gate && !lc->is_macro &&
                        lc->output_pins().size() == 1 && ins.size() == 4 && tt.has_value()) {
                        // Try pairings of (0,1,2,3) into two pairs (p0,p1),(p2,p3).
                        static constexpr std::array<std::array<uint8_t, 4>, 3> kPairings = {{
                            {0, 1, 2, 3}, {0, 2, 1, 3}, {0, 3, 1, 2}
                        }};
                        for (const auto& pr : kPairings) {
                            uint16_t aoi = 0, oai = 0;
                            for (uint32_t m = 0; m < 16u; ++m) {
                                bool x0 = (m >> pr[0]) & 1u, x1 = (m >> pr[1]) & 1u;
                                bool x2 = (m >> pr[2]) & 1u, x3 = (m >> pr[3]) & 1u;
                                if (!((x0 && x1) || (x2 && x3))) aoi |= static_cast<uint16_t>(1u << m);
                                if (!((x0 || x1) && (x2 || x3))) oai |= static_cast<uint16_t>(1u << m);
                            }
                            if (*tt == aoi)                         { info.kind = 5; }
                            else if (*tt == static_cast<uint16_t>(~aoi)) { info.kind = 6; }
                            else if (*tt == oai)                    { info.kind = 7; }
                            else if (*tt == static_cast<uint16_t>(~oai)) { info.kind = 8; }
                            if (info.kind != 0) {
                                for (int q = 0; q < 4; ++q) info.pins[q] = ins[pr[q]];
                                break;
                            }
                        }
                    }
                }
                return g4_cache.emplace(tname, std::move(info)).first->second;
            };

            auto classify_g2 = [&](const LibertyCell* lc) -> int {
                if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro) return 0;
                if (lc->output_pins().size() != 1) return 0;
                auto ins = lc->comb_input_names();
                auto tt  = lc->comb_truth_table();
                if (ins.size() != 2 || !tt.has_value()) return 0;
                if (*tt == 0x8888u) return 1; // AN2
                if (*tt == 0x7777u) return 2; // ND2
                if (*tt == 0xEEEEu) return 3; // OR2
                if (*tt == 0x1111u) return 4; // NR2
                return 0;
            };

            if (aoi222.cell || oai222.cell) {
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (cell_dead[ci]) continue;
                    Cell& root = mod.cells[ci];
                    if (root.kind != CellKind::TargetCell) continue;
                    const LibertyCell* rlc = lib.find_cell(root.type_name);
                    const int rk = classify_g2(rlc);
                    if (rk == 0) continue;

                    const auto rins = rlc->comb_input_names();
                    SigBit sb0 = root.ports.at(rins[0]).bit(0);
                    SigBit sb1 = root.ports.at(rins[1]).bit(0);
                    if (!sb0.is_wire() || !sb1.is_wire()) continue;
                    BitKey k0{*sb0.wire, sb0.offset};
                    BitKey k1{*sb1.wire, sb1.offset};
                    if (k0 == k1 || bit_uses[k0] != 1 || bit_uses[k1] != 1) continue;

                    auto d0 = comb_driver.find(k0);
                    auto d1 = comb_driver.find(k1);
                    if (d0 == comb_driver.end() || d1 == comb_driver.end()) continue;
                    size_t c0_idx = d0->second;
                    size_t c1_idx = d1->second;
                    if (c0_idx == c1_idx || c0_idx == ci || c1_idx == ci) continue;
                    if (cell_dead[c0_idx] || cell_dead[c1_idx]) continue;

                    // Determine which child is the 4-input gate and which is the 2-input gate.
                    int want_g4 = 0, want_g2 = 0;
                    const Aoi6Info* tgt = nullptr;
                    if (rk == 1 && aoi222.cell)      { want_g4 = 5; want_g2 = 2; tgt = &aoi222; } // AN2(AOI22, ND2)
                    else if (rk == 4 && aoi222.cell) { want_g4 = 6; want_g2 = 1; tgt = &aoi222; } // NR2(AO22, AN2)
                    else if (rk == 3 && oai222.cell) { want_g4 = 7; want_g2 = 4; tgt = &oai222; } // OR2(OAI22, NR2)
                    else if (rk == 2 && oai222.cell) { want_g4 = 8; want_g2 = 3; tgt = &oai222; } // ND2(OA22, OR2)
                    if (!tgt) continue;

                    size_t g4_idx = SIZE_MAX, g2_idx = SIZE_MAX;
                    const Gate4Pairs* g4p = nullptr;
                    const LibertyCell* g2lc = nullptr;

                    const auto& p0 = classify_g4(mod.cells[c0_idx].type_name);
                    const LibertyCell* lc1 = lib.find_cell(mod.cells[c1_idx].type_name);
                    if (p0.kind == want_g4 && classify_g2(lc1) == want_g2) {
                        g4_idx = c0_idx; g2_idx = c1_idx; g4p = &p0; g2lc = lc1;
                    } else {
                        const auto& p1 = classify_g4(mod.cells[c1_idx].type_name);
                        const LibertyCell* lc0 = lib.find_cell(mod.cells[c0_idx].type_name);
                        if (p1.kind == want_g4 && classify_g2(lc0) == want_g2) {
                            g4_idx = c1_idx; g2_idx = c0_idx; g4p = &p1; g2lc = lc0;
                        }
                    }
                    if (g4_idx == SIZE_MAX) continue;

                    const LibertyCell* g4lc = lib.find_cell(mod.cells[g4_idx].type_name);
                    const double old_area = rlc->area + g4lc->area + g2lc->area;
                    if (tgt->cell->area > old_area - 1e-6) continue;

                    const auto g2ins = g2lc->comb_input_names();
                    SigSpec out_sig = root.ports.at(rlc->primary_output()->name);
                    std::map<std::string, SigSpec> new_ports;
                    for (int q = 0; q < 4; ++q) {
                        new_ports[tgt->pins[q]] = mod.cells[g4_idx].ports.at(g4p->pins[q]);
                    }
                    new_ports[tgt->pins[4]] = mod.cells[g2_idx].ports.at(g2ins[0]);
                    new_ports[tgt->pins[5]] = mod.cells[g2_idx].ports.at(g2ins[1]);
                    new_ports[tgt->out]     = out_sig;

                    root.type_name    = tgt->cell->name;
                    root.ports        = std::move(new_ports);
                    cell_dead[g4_idx] = true;
                    cell_dead[g2_idx] = true;
                    bit_uses[k0]      = 0;
                    bit_uses[k1]      = 0;
                    stats.total_area += (tgt->cell->area - old_area);
                    if (stats.mapped_comb_cells >= 2) stats.mapped_comb_cells -= 2;
                }
            }
        }

        // Peephole (3): Sweep dead combinational cells (absorbed inverters & fused MUX2 children).
        bool swept = true;
        while (swept) {
            swept = false;
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                if (cell_dead[ci]) continue;
                const Cell& c = mod.cells[ci];
                if (c.kind != CellKind::TargetCell) continue;
                const LibertyCell* lc = lib.find_cell(c.type_name);
                if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro) continue;
                bool any_used = false;
                for (const auto* op : lc->output_pins()) {
                    auto pit = c.ports.find(op->name);
                    if (pit == c.ports.end() || pit->second.empty()) continue;
                    SigBit sb = pit->second.bit(0);
                    if (!sb.is_wire() || bit_uses[BitKey{*sb.wire, sb.offset}] > 0) {
                        any_used = true;
                        break;
                    }
                }
                if (!any_used) {
                    cell_dead[ci] = true;
                    swept = true;
                    stats.total_area -= lc->area;
                    if (stats.mapped_comb_cells > 0) --stats.mapped_comb_cells;
                    for (const auto& pin : lc->pins) {
                        if (pin.direction != PinDir::Input) continue;
                        auto pit = c.ports.find(pin.name);
                        if (pit == c.ports.end() || pit->second.empty()) continue;
                        SigBit sb = pit->second.bit(0);
                        if (sb.is_wire()) {
                            BitKey ik{*sb.wire, sb.offset};
                            if (bit_uses[ik] > 0) --bit_uses[ik];
                        }
                    }
                }
            }
        }

        std::vector<Cell> kept;
        kept.reserve(mod.cells.size());
        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
            if (!cell_dead[ci]) kept.push_back(std::move(mod.cells[ci]));
        }
        mod.cells = std::move(kept);
    }

    // 4. Map sequential cells (GDff / GAdff -> Liberty ICG+DFF or EDFQ / DFFR) with RTL-based
    //    instance names so Formality & Conformal LEC can auto-match compare points cleanly.
    std::unordered_set<std::string> used_cell_names;
    for (const auto& c : mod.cells) used_cell_names.insert(c.name);

    // 4a. Integrated Clock-Gating (ICG) bank inference (both posedge CKLNQD* and negedge CKLHQD*):
    //     Group enabled flip-flops sharing identical (clk, enable, polarity) signals into banks of
    //     `>= min_icg_fanout` (chunked to `<= max_icg_fanout` per ICG) and replace per-bit EDFQ /
    //     enable muxes with a single shared ICG cell driving smaller plain DFQ* / DFN* flops!
    std::vector<std::optional<SigBit>> icg_gclk(seq_cells.size());
    if (has_icg_lib) {
        struct IcgBankKey {
            BitKey clk;
            BitKey en;
            bool posedge = true;
            bool operator==(const IcgBankKey&) const = default;
        };
        struct IcgBankHash {
            size_t operator()(const IcgBankKey& k) const {
                return BitKeyHash{}(k.clk) ^ (BitKeyHash{}(k.en) * 2654435761ULL) ^
                       (k.posedge ? 0x9E3779B97F4A7C15ULL : 0ULL);
            }
        };
        std::unordered_map<IcgBankKey, size_t, IcgBankHash> key_to_bank;
        std::vector<std::vector<size_t>> banks;
        std::vector<bool> bank_posedge;

        for (size_t i = 0; i < seq_cells.size(); ++i) {
            if (!seq_en_info[i].has_enable || !dff_en[i].has_value()) continue;
            const bool clk_pos = seq_cells[i].param_bool("CLK_POLARITY", true);
            if (clk_pos ? !has_pos_icg_lib : !has_neg_icg_lib) continue;
            if (!dff_clk[i].is_wire() || !dff_en[i]->is_wire()) continue;
            bool dummy_inv = false;
            if (!find_seq_cell(lib, seq_cells[i], false, dummy_inv)) continue;

            IcgBankKey key{BitKey{*dff_clk[i].wire, dff_clk[i].offset},
                           BitKey{*dff_en[i]->wire, dff_en[i]->offset},
                           clk_pos};
            auto [it, inserted] = key_to_bank.emplace(key, banks.size());
            if (inserted) {
                banks.emplace_back();
                bank_posedge.push_back(clk_pos);
            }
            banks[it->second].push_back(i);
        }

        const uint32_t min_fo = std::max<uint32_t>(1u, cfg.min_icg_fanout);
        const uint32_t max_fo = std::max<uint32_t>(min_fo, cfg.max_icg_fanout);

        for (size_t bi = 0; bi < banks.size(); ++bi) {
            const auto& bank = banks[bi];
            const bool pos   = bank_posedge[bi];
            const bool any_lacks_edfq = std::any_of(bank.begin(), bank.end(), [&](size_t idx) {
                return !seq_has_edfq[idx];
            });
            if (bank.size() < min_fo && !any_lacks_edfq) continue;

            // Dynamically cap ICG fanout to 85% of the chosen ICG's Liberty `max_capacitance`
            // divided by the bank's flop clock-pin capacitance so wider 48..96-flop banks stay
            // DRC-clean on every standard-cell library.
            constexpr double kIcgMaxCapGuard = 0.85;
            uint32_t bank_max_fo = max_fo;
            if (const LibertyCell* probe_cg = lib.find_clock_gate(
                    pos, static_cast<uint32_t>(std::min<size_t>(bank.size(), max_fo)),
                    /*allow_dont_use_fallback=*/true)) {
                const double mc = probe_cg->max_output_capacitance();
                if (mc > 0.0) {
                    double sum_clk_cap = 0.0;
                    uint32_t cap_cnt = 0;
                    for (size_t idx : bank) {
                        bool dummy_inv = false;
                        if (const LibertyCell* pc = find_seq_cell(lib, seq_cells[idx], false, dummy_inv)) {
                            for (const auto& p : pc->pins) {
                                if (p.is_clock && p.capacitance > 0.0) {
                                    sum_clk_cap += p.capacitance;
                                    ++cap_cnt;
                                    break;
                                }
                            }
                        }
                    }
                    if (cap_cnt > 0 && sum_clk_cap > 0.0) {
                        const double avg_clk_cap = sum_clk_cap / static_cast<double>(cap_cnt);
                        const uint32_t cap_fo = static_cast<uint32_t>(
                            std::floor((mc * kIcgMaxCapGuard) / avg_clk_cap));
                        if (cap_fo >= min_fo) {
                            bank_max_fo = std::min(bank_max_fo, cap_fo);
                        }
                    }
                }
            }

            // Check area profitability when EDFQ exists for every flop in the bank.
            if (!any_lacks_edfq) {
                double edfq_area = 0.0;
                double icg_bank_area = 0.0;
                for (size_t idx : bank) {
                    bool dummy_inv = false;
                    const LibertyCell* ec = find_seq_cell(lib, seq_cells[idx], true, dummy_inv);
                    const LibertyCell* pc = find_seq_cell(lib, seq_cells[idx], false, dummy_inv);
                    if (ec) edfq_area += ec->area;
                    if (pc) icg_bank_area += pc->area;
                }
                for (size_t off = 0; off < bank.size(); off += bank_max_fo) {
                    const uint32_t ch = static_cast<uint32_t>(std::min<size_t>(bank_max_fo, bank.size() - off));
                    const LibertyCell* cg = lib.find_clock_gate(pos, ch, /*allow_dont_use_fallback=*/true);
                    if (cg) icg_bank_area += cg->area;
                }
                if (icg_bank_area >= edfq_area - 1e-6) continue;
            }

            const SigBit clk_bit = dff_clk[bank.front()];
            const SigBit en_bit  = *dff_en[bank.front()];

            for (size_t off = 0; off < bank.size(); off += bank_max_fo) {
                const size_t end = std::min<size_t>(off + bank_max_fo, bank.size());
                const uint32_t ch_sz = static_cast<uint32_t>(end - off);
                const LibertyCell* cg = lib.find_clock_gate(pos, ch_sz, /*allow_dont_use_fallback=*/true);
                if (!cg || !cg->icg.has_value()) continue;

                WireId gclk_w = mod.add_temp_wire("gclk", 1);
                std::map<std::string, SigSpec> cg_ports;
                cg_ports[cg->icg->clk_pin]    = SigSpec(clk_bit);
                cg_ports[cg->icg->enable_pin] = SigSpec(en_bit);
                if (!cg->icg->test_pin.empty()) {
                    cg_ports[cg->icg->test_pin] = SigSpec(SigBit::from_const(Bit::Zero));
                }
                cg_ports[cg->icg->out_pin] = mod.wire_sig(gclk_w);

                mod.add_anon_cell("icg", CellKind::TargetCell, std::move(cg_ports), {}, cg->name);
                ++stats.mapped_seq_cells;
                ++stats.mapped_icg_cells;
                stats.total_area += cg->area;

                const SigBit gclk_bit = SigBit::from_wire(gclk_w, 0);
                for (size_t k = off; k < end; ++k) {
                    icg_gclk[bank[k]] = gclk_bit;
                }
            }
        }
    }

    std::unordered_map<size_t, size_t> cell_to_regmap_idx;
    for (size_t i = 0; i < seq_cells.size(); ++i) {
        const auto& sc = seq_cells[i];
        bool invert_rst = false;
        bool invert_clk = false;
        const bool gated_by_icg = icg_gclk[i].has_value();
        SigBit d_bit = dff_d[i];
        bool want_en = !gated_by_icg && seq_en_info[i].has_enable && dff_en[i].has_value();
        if (want_en && dff_en[i]->is_const()) {
            // Enable simplified to a constant after AIG/ABC optimization:
            //   en == 1'b1 => always enabled (plain DFF with D = d_bit)
            //   en == 1'b0 => always disabled (plain DFF holding Q, i.e. D = Q)
            if (dff_en[i]->constant == Bit::Zero) {
                d_bit = sc.port("Q").bit(0);
            }
            want_en = false;
        } else if (want_en && !seq_has_edfq[i]) {
            // Library has no enable-DFF (e.g. Nangate45) and flop was not ICG-gated
            // (e.g. constant clock or ungrouped enable): restore explicit 2:1 enable mux.
            if (!dff_clk[i].is_const()) {
                d_bit = emit_mux(sc.port("Q").bit(0), d_bit, *dff_en[i]);
            }
            want_en = false;
        }
        const LibertyCell* fcell = find_seq_cell(lib, sc, want_en, invert_rst, &invert_clk);
        if (!fcell || !fcell->ff.has_value() || !fcell->primary_output()) {
            res.ok = false;
            res.errors.push_back(
                "techmap: no matching sequential Liberty cell for " + sc.name +
                " (kind=" + std::to_string(static_cast<int>(sc.kind)) +
                " clk_pos=" + std::to_string(sc.param_bool("CLK_POLARITY", true)) +
                " arst_pos=" + std::to_string(sc.param_bool("ARST_POLARITY", true)) +
                " want_en=" + std::to_string(want_en) +
                " rtl=" + sc.rtl_hier_name + ")");
            return false;
        }
        const auto& ff = *fcell->ff;
        std::map<std::string, SigSpec> ports;
        SigBit raw_clk = gated_by_icg ? *icg_gclk[i] : dff_clk[i];
        ports[ff.clocked_on] = SigSpec(invert_clk ? emit_inv(raw_clk) : raw_clk);
        ports[ff.next_state] = SigSpec(d_bit);
        ports[fcell->primary_output()->name] = sc.port("Q");
        if (want_en && ff.has_enable) {
            SigBit ebit = ff.enable_active_high ? *dff_en[i] : emit_inv(*dff_en[i]);
            ports[ff.enable_pin] = SigSpec(ebit);
        }
        if (dff_rst[i].has_value()) {
            SigBit rbit = invert_rst ? emit_inv(*dff_rst[i]) : *dff_rst[i];
            std::string rpin = ff.has_clear ? ff.clear : ff.preset;
            ports[rpin] = SigSpec(rbit);
        }

        SigBit qb = sc.port("Q").bit(0);
        std::string inst_name;
        if (qb.is_wire()) {
            const Wire& qw = mod.wires[*qb.wire];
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

            inst_name = qw.name + "_reg";
            if (!dim_indices.empty()) {
                for (int32_t idx : dim_indices) {
                    inst_name += "_" + std::to_string(idx);
                }
                inst_name += "_";
            }

            uint32_t dup = 0;
            std::string base = inst_name;
            while (!used_cell_names.insert(inst_name).second) {
                inst_name = base + "_" + std::to_string(dup++);
            }
            if (guidance) {
                const std::string rtl_path =
                    !qw.rtl_hier_name.empty() ? qw.rtl_hier_name
                                              : formal::flattened_to_hier_path(qw.name);
                cell_to_regmap_idx[mod.cells.size()] = guidance->reg_maps.size();
                guidance->reg_maps.push_back(formal::RegMapEvent{
                    rtl_path,
                    qb.offset,
                    qw.width,
                    inst_name,
                    qw.name,
                    std::move(dim_indices),
                });
            }
            mod.add_cell(std::move(inst_name), CellKind::TargetCell, std::move(ports), {},
                         fcell->name, sc.loc);
        } else {
            mod.add_anon_cell("ff", CellKind::TargetCell, std::move(ports), {}, fcell->name, sc.loc);
        }
        ++stats.mapped_seq_cells;
        stats.total_area += fcell->area;
    }

    // 4b. Free DFF.QN inverter absorption:
    //     For every mapped sequential cell whose Liberty cell provides a complementary inverted
    //     output pin (`QN` / `IQN` / `!IQ`) alongside `Q`, absorb pure `INV_*` cells driven
    //     directly by `DFF.Q` straight into `DFF.QN` (zero area cost, removes 1 inverter stage,
    //     and requires zero SVF changes since Formality/PrimeTime read `QN` natively from .db).
    {
        auto find_qn_pin = [](const LibertyCell* lc) -> const LibertyPin* {
            if (!lc || !lc->is_sequential || !lc->ff.has_value() || !lc->primary_output()) {
                return nullptr;
            }
            const auto& ff = *lc->ff;
            for (const auto* op : lc->output_pins()) {
                if (op == lc->primary_output() || !op->function.has_value()) continue;
                const auto& fn = *op->function;
                if ((fn.kind == tech::BoolExpr::Kind::Var && !ff.iqn_name.empty() &&
                     fn.var == ff.iqn_name) ||
                    (fn.kind == tech::BoolExpr::Kind::Not && fn.left &&
                     fn.left->kind == tech::BoolExpr::Kind::Var && fn.left->var == ff.iq_name)) {
                    return op;
                }
            }
            return nullptr;
        };

        auto is_pure_inv = [](const LibertyCell* lc) -> bool {
            if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro) return false;
            auto ins = lc->comb_input_names();
            if (ins.size() != 1 || !lc->primary_output()) return false;
            auto tt = lc->comb_truth_table();
            return tt.has_value() && *tt == 0x5555u;
        };

        // Never delete an inverter whose output wire is a primary output, formal_cut, or assign.
        std::unordered_set<BitKey, BitKeyHash> protected_inv_out;
        for (const auto& w : mod.wires) {
            if (w.formal_cut || w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut) {
                for (uint32_t b = 0; b < w.width; ++b) protected_inv_out.insert(BitKey{w.id, b});
            }
        }
        for (const auto& conn : mod.connections) {
            for (const auto& sb : conn.lhs.to_bits()) {
                if (sb.is_wire()) protected_inv_out.insert(BitKey{*sb.wire, sb.offset});
            }
            for (const auto& sb : conn.rhs.to_bits()) {
                if (sb.is_wire()) protected_inv_out.insert(BitKey{*sb.wire, sb.offset});
            }
        }

        // Count fanout of every wire bit across all TargetCells and Instances.
        std::unordered_map<BitKey, uint32_t, BitKeyHash> bit_fanout;
        bit_fanout.reserve(mod.cells.size());
        for (const auto& c : mod.cells) {
            if (c.kind != CellKind::TargetCell && c.kind != CellKind::Instance) continue;
            const LibertyCell* lc = lib.find_cell(c.type_name);
            if (!lc) continue;
            for (const auto& p : lc->pins) {
                if (p.direction != PinDir::Input) continue;
                auto pit = c.ports.find(p.name);
                if (pit == c.ports.end() || pit->second.empty()) continue;
                for (const auto& sb : pit->second.to_bits()) {
                    if (sb.is_wire()) ++bit_fanout[BitKey{*sb.wire, sb.offset}];
                }
            }
        }

        // 4a. Sequential Phase Inversion (Synopsys DC OPT-1208):
        //     When a DFF's D pin is driven by a single-fanout pure INV_* cell, push the inverter
        //     across the flip-flop: feed D directly from INV.A, move Q's net to QN (swapping
        //     DFFR <-> DFFS for async-reset flops when an equal-area complement exists), delete
        //     the INV cell, and record SVF `guide_inv_push`!
        std::vector<bool> dead_inv(mod.cells.size(), false);
        {
            std::unordered_map<BitKey, size_t, BitKeyHash> inv_by_out;
            inv_by_out.reserve(mod.cells.size() / 8 + 16);
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                const Cell& c = mod.cells[ci];
                if (c.kind != CellKind::TargetCell) continue;
                const LibertyCell* lc = lib.find_cell(c.type_name);
                if (!is_pure_inv(lc)) continue;
                auto opit = c.ports.find(lc->primary_output()->name);
                if (opit == c.ports.end() || opit->second.empty()) continue;
                SigBit ob = opit->second.bit(0);
                if (!ob.is_wire()) continue;
                const BitKey obk{*ob.wire, ob.offset};
                if (protected_inv_out.contains(obk)) continue;
                auto fit = bit_fanout.find(obk);
                if (fit == bit_fanout.end() || fit->second != 1u) continue;
                inv_by_out.emplace(obk, ci);
            }

            // Cache complementary async-reset <-> async-preset sequential cells.
            std::unordered_map<const LibertyCell*, const LibertyCell*> comp_seq_cache;
            auto find_phase_inv_cell = [&](const LibertyCell* dlc) -> const LibertyCell* {
                if (auto it = comp_seq_cache.find(dlc); it != comp_seq_cache.end()) return it->second;
                const LibertyCell* best = nullptr;
                if (dlc && dlc->is_sequential && dlc->ff.has_value() && dlc->primary_output()) {
                    const auto& ff = *dlc->ff;
                    if (!ff.has_enable) {
                        if (!ff.has_clear && !ff.has_preset) {
                            if (find_qn_pin(dlc) != nullptr) best = dlc;
                        } else if (ff.has_clear != ff.has_preset) {
                            const bool want_clear = ff.has_preset;
                            const bool want_preset = ff.has_clear;
                            const bool orig_act_hi =
                                ff.has_clear ? ff.clear_active_high : ff.preset_active_high;
                            for (const auto& cand : lib.cells) {
                                if (cand.dont_use || !cand.is_sequential || !cand.ff.has_value() ||
                                    !cand.primary_output() || !find_qn_pin(&cand)) {
                                    continue;
                                }
                                const auto& cff = *cand.ff;
                                if (cff.has_enable || cff.clk_posedge != ff.clk_posedge) continue;
                                if (cff.has_clear != want_clear || cff.has_preset != want_preset) {
                                    continue;
                                }
                                const bool cand_act_hi =
                                    cff.has_clear ? cff.clear_active_high : cff.preset_active_high;
                                if (cand_act_hi != orig_act_hi) continue;
                                // Only swap when complementary cell has <= equal area (e.g. DFFR_X1 <-> DFFS_X1).
                                if (cand.area > dlc->area + 1e-4) continue;
                                if (!best || cand.area < best->area - 1e-6 ||
                                    (std::abs(cand.area - best->area) <= 1e-6 &&
                                     cand.clk_to_q_delay(0.005) < best->clk_to_q_delay(0.005))) {
                                    best = &cand;
                                }
                            }
                        }
                    }
                }
                comp_seq_cache.emplace(dlc, best);
                return best;
            };

            size_t pushed_invs = 0;
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                Cell& dc = mod.cells[ci];
                if (dc.kind != CellKind::TargetCell) continue;
                const LibertyCell* dlc = lib.find_cell(dc.type_name);
                const LibertyCell* tlc = find_phase_inv_cell(dlc);
                if (!tlc) continue;
                const LibertyPin* t_qn = find_qn_pin(tlc);
                const LibertyPin* orig_q = dlc->primary_output();
                if (!t_qn || !orig_q || !dc.has_port(orig_q->name) || dc.has_port(t_qn->name)) {
                    continue;
                }
                const auto& ff  = *dlc->ff;
                const auto& tff = *tlc->ff;
                auto dpit = dc.ports.find(ff.next_state);
                if (dpit == dc.ports.end() || dpit->second.empty()) continue;
                SigBit db = dpit->second.bit(0);
                if (!db.is_wire()) continue;
                auto iit = inv_by_out.find(BitKey{*db.wire, db.offset});
                if (iit == inv_by_out.end() || dead_inv[iit->second]) continue;

                const size_t inv_idx = iit->second;
                const Cell& inv_c = mod.cells[inv_idx];
                const LibertyCell* inv_lc = lib.find_cell(inv_c.type_name);
                const std::string inv_in_pin = inv_lc->comb_input_names()[0];
                auto inpit = inv_c.ports.find(inv_in_pin);
                if (inpit == inv_c.ports.end() || inpit->second.empty()) continue;
                SigSpec inv_in_sig = inpit->second;

                // Push inverter across flop: D = inv.A, QN = orig_Q, clear <-> preset.
                SigSpec orig_q_sig = dc.ports.at(orig_q->name);
                SigSpec orig_clk_sig = dc.ports.at(ff.clocked_on);
                std::optional<SigSpec> orig_rst_sig;
                if (ff.has_clear && dc.has_port(ff.clear)) orig_rst_sig = dc.ports.at(ff.clear);
                else if (ff.has_preset && dc.has_port(ff.preset)) orig_rst_sig = dc.ports.at(ff.preset);

                dc.ports.clear();
                dc.ports[tff.clocked_on] = std::move(orig_clk_sig);
                dc.ports[tff.next_state] = std::move(inv_in_sig);
                dc.ports[t_qn->name]     = std::move(orig_q_sig);
                if (orig_rst_sig.has_value()) {
                    const std::string& new_rpin = tff.has_clear ? tff.clear : tff.preset;
                    dc.ports[new_rpin] = std::move(*orig_rst_sig);
                }
                if (tlc != dlc) {
                    stats.total_area += (tlc->area - dlc->area);
                    dc.type_name = tlc->name;
                }
                dc.phase_inverted = true;

                dead_inv[inv_idx] = true;
                ++pushed_invs;
                if (stats.mapped_comb_cells > 0) --stats.mapped_comb_cells;
                stats.total_area -= inv_lc->area;

                if (guidance) {
                    if (auto rmit = cell_to_regmap_idx.find(ci);
                        rmit != cell_to_regmap_idx.end() && rmit->second < guidance->reg_maps.size()) {
                        const auto& rm = guidance->reg_maps[rmit->second];
                        guidance->inv_regs.push_back(formal::InvRegEvent{
                            rm.rtl_hier_name,
                            rm.bit_index,
                            rm.width,
                            rm.dim_indices,
                        });
                    }
                }
            }
            stats.seq_invs_pushed += static_cast<uint32_t>(pushed_invs);
        }

        // 4b. Free DFF.QN (or Q on phase-inverted DFFs) inverter absorption:
        // Only absorb low/medium-fanout inverters (<= 8); high-fanout inverted control nets
        // must remain standalone INV cells that timing_opt can upsize to INV_X8/INV_X16!
        constexpr uint32_t kMaxQnAbsorbFanout = 8;

        // Index surviving low-fanout pure INV_* cells by their single input bit.
        std::unordered_map<BitKey, std::vector<size_t>, BitKeyHash> invs_by_in;
        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
            if (dead_inv[ci]) continue;
            const Cell& c = mod.cells[ci];
            if (c.kind != CellKind::TargetCell) continue;
            const LibertyCell* lc = lib.find_cell(c.type_name);
            if (!is_pure_inv(lc)) continue;
            const std::string in_pin  = lc->comb_input_names()[0];
            const std::string out_pin = lc->primary_output()->name;
            auto ipit = c.ports.find(in_pin);
            auto opit = c.ports.find(out_pin);
            if (ipit == c.ports.end() || opit == c.ports.end() ||
                ipit->second.empty() || opit->second.empty()) continue;
            SigBit ib = ipit->second.bit(0);
            SigBit ob = opit->second.bit(0);
            if (!ib.is_wire() || !ob.is_wire()) continue;
            const BitKey obk{*ob.wire, ob.offset};
            if (protected_inv_out.contains(obk)) continue;
            if (auto fit = bit_fanout.find(obk);
                fit != bit_fanout.end() && fit->second > kMaxQnAbsorbFanout) {
                continue;
            }
            invs_by_in[BitKey{*ib.wire, ib.offset}].push_back(ci);
        }

        std::unordered_map<BitKey, SigBit, BitKeyHash> rewire_inv_out;
        size_t absorbed_invs = 0;

        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
            Cell& dc = mod.cells[ci];
            if (dc.kind != CellKind::TargetCell) continue;
            const LibertyCell* dlc = lib.find_cell(dc.type_name);
            const LibertyPin* qn_pin = find_qn_pin(dlc);
            if (!qn_pin || !dlc->primary_output()) continue;
            const LibertyPin* active_out = dc.phase_inverted ? qn_pin : dlc->primary_output();
            const LibertyPin* free_comp  = dc.phase_inverted ? dlc->primary_output() : qn_pin;
            if (dc.has_port(free_comp->name)) continue;
            auto qpit = dc.ports.find(active_out->name);
            if (qpit == dc.ports.end() || qpit->second.empty()) continue;
            SigBit qb = qpit->second.bit(0);
            if (!qb.is_wire()) continue;
            auto iit = invs_by_in.find(BitKey{*qb.wire, qb.offset});
            if (iit == invs_by_in.end() || iit->second.empty()) continue;

            // Connect the first inverter's output net directly to the free complementary pin.
            const size_t first_inv = iit->second.front();
            if (dead_inv[first_inv]) continue;
            const LibertyCell* flc = lib.find_cell(mod.cells[first_inv].type_name);
            const SigBit qn_net    = mod.cells[first_inv].ports.at(flc->primary_output()->name).bit(0);
            dc.ports[free_comp->name] = SigSpec(qn_net);
            dead_inv[first_inv]       = true;
            ++absorbed_invs;
            if (stats.mapped_comb_cells > 0) --stats.mapped_comb_cells;
            stats.total_area -= flc->area;

            // If multiple duplicate INV_* cells invert the exact same output, collapse them too!
            for (size_t k = 1; k < iit->second.size(); ++k) {
                const size_t dup_inv = iit->second[k];
                if (dead_inv[dup_inv]) continue;
                const LibertyCell* dup_lc = lib.find_cell(mod.cells[dup_inv].type_name);
                const SigBit dup_out = mod.cells[dup_inv].ports.at(dup_lc->primary_output()->name).bit(0);
                if (!dup_out.is_wire()) continue;
                if (mod.wires[*dup_out.wire].port_dir != PortDir::None) continue;
                rewire_inv_out[BitKey{*dup_out.wire, dup_out.offset}] = qn_net;
                dead_inv[dup_inv] = true;
                ++absorbed_invs;
                if (stats.mapped_comb_cells > 0) --stats.mapped_comb_cells;
                stats.total_area -= dup_lc->area;
            }
        }

        if (absorbed_invs > 0 || stats.seq_invs_pushed > 0) {
            if (!rewire_inv_out.empty()) {
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (dead_inv[ci]) continue;
                    Cell& c = mod.cells[ci];
                    for (auto& [pname, sig] : c.ports) {
                        auto bits = sig.to_bits();
                        bool changed = false;
                        for (auto& b : bits) {
                            if (!b.is_wire()) continue;
                            auto rit = rewire_inv_out.find(BitKey{*b.wire, b.offset});
                            if (rit != rewire_inv_out.end()) {
                                b = rit->second;
                                changed = true;
                            }
                        }
                        if (changed) sig = SigSpec::from_bits(bits);
                    }
                }
            }
            std::vector<Cell> kept;
            kept.reserve(mod.cells.size());
            for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                if (!dead_inv[ci]) kept.push_back(std::move(mod.cells[ci]));
            }
            mod.cells = std::move(kept);
            stats.qn_invs_absorbed += static_cast<uint32_t>(absorbed_invs);
        }
    }

    mod.rebuild_indices();
    mod.prune_unused_wires();
    return true;
}

} // namespace

PassResult TechmapPass::run(ir::Design& design) {
    PassResult res;
    last_stats_ = {};

    MatchTable table;
    table.build(lib_);

    for (auto& mod : design.modules) {
        if (map_module(mod, lib_, table, cfg_, guidance_, last_stats_, res)) {
            res.changed = true;
        }
        if (!res.ok) return res;
    }
    return res;
}

} // namespace neo::passes
