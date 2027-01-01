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

#include "test_framework.hpp"

#include "neo/aig/aig.hpp"
#include "neo/aig/aig_opt.hpp"
#include "neo/aig/cuts.hpp"
#include "neo/formal/cec.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/passes/aig_opt.hpp"
#include "neo/passes/bitblast.hpp"
#include "neo/passes/opt_clean.hpp"
#include "neo/passes/pass.hpp"
#include "neo/passes/proc_lower.hpp"

using namespace neo;

NEO_TEST(aig_strash_and_local_identities) {
    aig::Aig g;
    auto a = g.make_pi();
    auto b = g.make_pi();

    NEO_EXPECT_EQ(g.make_and(a, aig::kConst0), aig::kConst0);
    NEO_EXPECT_EQ(g.make_and(a, aig::kConst1), a);
    NEO_EXPECT_EQ(g.make_and(a, a), a);
    NEO_EXPECT_EQ(g.make_and(a, aig::aig_neg(a)), aig::kConst0);

    // Commutative structural hashing: (a & b) == (b & a) -> 1 AND node total.
    auto ab1 = g.make_and(a, b);
    auto ab2 = g.make_and(b, a);
    NEO_EXPECT_EQ(ab1, ab2);
    NEO_EXPECT_EQ(g.num_ands(), 1u);

    // 2-level absorption: (a & b) & a == a & b, (a & b) & ~a == 0.
    NEO_EXPECT_EQ(g.make_and(ab1, a), ab1);
    NEO_EXPECT_EQ(g.make_and(ab1, aig::aig_neg(a)), aig::kConst0);
}

NEO_TEST(aig_balance_reduces_and_chain_depth) {
    aig::Aig g;
    std::vector<aig::AigLit> xs;
    for (int i = 0; i < 8; ++i) xs.push_back(g.make_pi());

    // Build unbalanced linear chain of depth 7: ((((((x0 & x1) & x2) & ...) & x7)
    aig::AigLit cur = xs[0];
    for (int i = 1; i < 8; ++i) {
        cur = g.make_and(cur, xs[i]);
    }
    g.add_po(cur);
    NEO_EXPECT_EQ(g.max_depth(), 7u);
    NEO_EXPECT_EQ(g.num_ands(), 7u);

    aig::Aig bal = aig::balance(g);
    NEO_EXPECT_EQ(bal.max_depth(), 3u); // log2(8) = 3!
    NEO_EXPECT_EQ(bal.num_ands(), 7u);
}

NEO_TEST(aig_fraig_collapses_deep_boolean_redundancies) {
    aig::Aig g;
    auto a = g.make_pi();
    auto b = g.make_pi();

    // Output 0: (a ^ b) ^ a  ==>  functionally identical to b (0 ANDs!)
    auto xor1 = g.make_xor(a, b);
    auto xor2 = g.make_xor(xor1, a);
    g.add_po(xor2);

    // Output 1: (a & b) | (a & ~b)  ==>  functionally identical to a (0 ANDs!)
    auto mux_id = g.make_or(g.make_and(a, b), g.make_and(a, aig::aig_neg(b)));
    g.add_po(mux_id);

    NEO_EXPECT(g.num_ands() >= 6u);

    uint32_t merges = 0;
    aig::Aig opt = aig::fraig(g, 4, &merges);
    NEO_EXPECT(merges > 0u);
    NEO_EXPECT_EQ(opt.num_ands(), 0u);
    NEO_EXPECT_EQ(opt.pos()[0], b);
    NEO_EXPECT_EQ(opt.pos()[1], a);
}

NEO_TEST(aig_4cut_enumeration_computes_exact_truth_tables) {
    aig::Aig g;
    auto a = g.make_pi();
    auto b = g.make_pi();
    auto c = g.make_pi();
    // mux(a, b, c) = (c & b) | (~c & a)
    auto m = g.make_mux(a, b, c);
    g.add_po(m);

    auto cuts = aig::enumerate_cuts(g, 4, 8);
    // Find the 3-leaf cut {a, b, c} on the root node and check its exact truth table.
    const uint32_t root = aig::aig_var(m);
    const bool root_neg = aig::aig_is_neg(m);
    bool found_3cut = false;
    for (const auto& cut : cuts[root]) {
        if (cut.size == 3 &&
            cut.leaves[0] == aig::aig_var(a) &&
            cut.leaves[1] == aig::aig_var(b) &&
            cut.leaves[2] == aig::aig_var(c)) {
            uint16_t tt = root_neg ? static_cast<uint16_t>(~cut.truth_table) : cut.truth_table;
            // For c=0 -> a (0xAAAA & 0x0F0F = 0x0A0A); for c=1 -> b (0xCCCC & 0xF0F0 = 0xC0C0)
            // Expected mux(a,b,c) truth table = 0xCACA
            NEO_EXPECT_EQ(tt, static_cast<uint16_t>(0xCACAu));
            found_3cut = true;
        }
    }
    NEO_EXPECT(found_3cut);
}

NEO_TEST(aig_opt_pass_reduces_redundant_rtl_and_passes_cec) {
    // Build a 4-bit circuit computing y = ((a ^ b) ^ a) + (b & ~b)  ==>  just b!
    ir::Design design;
    ir::Module& mod = design.add_module("redundant_logic");
    design.top_module = mod.id;

    auto a = mod.add_wire("a", 4, ir::PortDir::Input);
    auto b = mod.add_wire("b", 4, ir::PortDir::Input);
    auto y = mod.add_wire("y", 4, ir::PortDir::Output);

    auto t1 = mod.add_temp_wire("t1", 4);
    auto t2 = mod.add_temp_wire("t2", 4);
    auto nb = mod.add_temp_wire("nb", 4);
    auto z  = mod.add_temp_wire("z",  4);

    mod.add_anon_cell("xor1", ir::CellKind::Xor, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(t1)}});
    mod.add_anon_cell("xor2", ir::CellKind::Xor, {{"A", mod.wire_sig(t1)}, {"B", mod.wire_sig(a)}, {"Y", mod.wire_sig(t2)}});
    mod.add_anon_cell("notb", ir::CellKind::Not, {{"A", mod.wire_sig(b)}, {"Y", mod.wire_sig(nb)}});
    mod.add_anon_cell("andz", ir::CellKind::And, {{"A", mod.wire_sig(b)}, {"B", mod.wire_sig(nb)}, {"Y", mod.wire_sig(z)}});
    mod.add_anon_cell("add",  ir::CellKind::Add, {{"A", mod.wire_sig(t2)}, {"B", mod.wire_sig(z)}, {"Y", mod.wire_sig(y)}});

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    NEO_EXPECT(bb.run(design).ok);

    ir::Design before_aig = design;

    passes::AigOptPass aig_pass;
    auto pr = aig_pass.run(design);
    NEO_EXPECT(pr.ok);

    // Every single gate should collapse away to direct wire connection y = b!
    NEO_EXPECT(aig_pass.last_stats().ands_before > 20u);
    NEO_EXPECT_EQ(aig_pass.last_stats().ands_after, 0u);

    // Formally prove optimized netlist == pre-AIG netlist via SAT CEC!
    auto eq = formal::check_equiv(before_aig, design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

#ifdef NEO_HAS_SLANG
NEO_TEST(slang_counter_aig_opt_formally_equivalent) {
    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts;
    opts.files.push_back(std::string(NEO_TEST_FIXTURES_DIR) + "/counter.sv");
    auto fres = fe.load(opts);
    NEO_EXPECT(fres.ok);

    passes::PassManager pre;
    pre.set_verify_each(true);
    pre.add<passes::ProcLowerPass>();
    pre.add<passes::OptCleanPass>();
    pre.add<passes::BitblastPass>();
    NEO_EXPECT(pre.run(fres.design).ok);

    ir::Design gold = fres.design;

    passes::PassManager opt;
    opt.set_verify_each(true);
    opt.add<passes::AigOptPass>();
    opt.add<passes::OptCleanPass>();
    NEO_EXPECT(opt.run(fres.design).ok);

    auto eq = formal::check_equiv(gold, fres.design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_dff_bits, 4u);
}
#endif

NEO_TEST(aig_npn4_rewriting_and_two_level_absorption) {
    // 1. Brummayer-Biere 2-level rules:
    //    ~(a & b) & ~a == ~a  (dual absorption -> 0 ANDs)
    //    ~(a & b) & ~(~a & b) == ~b (resolution -> 0 ANDs)
    {
        aig::Aig g;
        auto a = g.make_pi();
        auto b = g.make_pi();
        auto ab   = g.make_and(a, b);
        auto nab  = g.make_and(aig::aig_neg(a), b);
        auto r1   = g.make_and(aig::aig_neg(ab), aig::aig_neg(a));
        auto r2   = g.make_and(aig::aig_neg(ab), aig::aig_neg(nab));
        g.add_po(r1);
        g.add_po(r2);
        auto clean = g.cleanup();
        NEO_EXPECT_EQ(clean.num_ands(), 0u);
        NEO_EXPECT_EQ(clean.pos()[0], aig::aig_neg(a));
        NEO_EXPECT_EQ(clean.pos()[1], aig::aig_neg(b));
    }

    // 2. Redundant 4-input MUX/XOR/MAJ3 cone:
    //    f(a,b,c,d) = ((a & b) | (c & d)) ^ ((a & b) & (c & d)) ... actually:
    //    y = (a & b & c) | (a & b & ~c) | (a & ~b & c) | (~a & b & c) == MAJ3(a,b,c) (4 ANDs!)
    //    plus z = (a ^ b) | (a & b) == a | b (1 AND instead of 4!)
    {
        aig::Aig g;
        auto a = g.make_pi();
        auto b = g.make_pi();
        auto c = g.make_pi();
        auto m1 = g.make_and(g.make_and(a, b), c);
        auto m2 = g.make_and(g.make_and(a, b), aig::aig_neg(c));
        auto m3 = g.make_and(g.make_and(a, aig::aig_neg(b)), c);
        auto m4 = g.make_and(g.make_and(aig::aig_neg(a), b), c);
        auto maj = g.make_or(g.make_or(m1, m2), g.make_or(m3, m4));
        auto xab = g.make_xor(a, b);
        auto or_ab = g.make_or(xab, g.make_and(a, b));
        g.add_po(maj);
        g.add_po(or_ab);

        const uint32_t before = g.num_ands();
        aig::AigOptConfig cfg;
        cfg.run_fraig = false; // verify pure NPN4 rewriting + balance!
        aig::Aig opt = aig::optimize(g, cfg);
        NEO_EXPECT(opt.num_ands() < before);
        NEO_EXPECT(opt.num_ands() <= 5u); // MAJ3 (4 ANDs) + a|b (1 AND) = <= 5 ANDs!

        // Exhaustive 8-input truth-table check on all 3 PIs.
        auto eval_aig = [](const aig::Aig& x, uint32_t mask) {
            std::vector<uint8_t> v(x.num_nodes(), 0);
            for (size_t i = 0; i < x.pis().size(); ++i) {
                v[x.pis()[i]] = static_cast<uint8_t>((mask >> i) & 1u);
            }
            for (uint32_t id = 1; id < x.num_nodes(); ++id) {
                const auto& n = x.node(id);
                if (n.is_pi) continue;
                uint8_t lv = v[aig::aig_var(n.left)] ^ (aig::aig_is_neg(n.left) ? 1u : 0u);
                uint8_t rv = v[aig::aig_var(n.right)] ^ (aig::aig_is_neg(n.right) ? 1u : 0u);
                v[id] = static_cast<uint8_t>(lv & rv);
            }
            std::pair<uint8_t, uint8_t> res;
            res.first  = v[aig::aig_var(x.pos()[0])] ^ (aig::aig_is_neg(x.pos()[0]) ? 1u : 0u);
            res.second = v[aig::aig_var(x.pos()[1])] ^ (aig::aig_is_neg(x.pos()[1]) ? 1u : 0u);
            return res;
        };
        for (uint32_t m = 0; m < 8u; ++m) {
            auto r_gold = eval_aig(g, m);
            auto r_opt  = eval_aig(opt, m);
            NEO_EXPECT_EQ(r_gold.first, r_opt.first);
            NEO_EXPECT_EQ(r_gold.second, r_opt.second);
        }
    }

    // 3. Linear 16-input XOR chain (like clmul / CRC / parity) balances from depth 30 -> depth 8!
    {
        aig::Aig g;
        std::vector<aig::AigLit> xs;
        for (int i = 0; i < 16; ++i) xs.push_back(g.make_pi());
        aig::AigLit acc = xs[0];
        for (int i = 1; i < 16; ++i) acc = g.make_xor(acc, xs[i]);
        g.add_po(acc);

        const uint32_t d_before = g.max_depth();
        aig::Aig bal = aig::balance(g);
        NEO_EXPECT(d_before >= 28u);
        NEO_EXPECT(bal.max_depth() <= 8u);
        NEO_EXPECT_EQ(bal.num_ands(), g.num_ands()); // same 45 ANDs, 3.75x shallower!
    }

    // 4. 6-input MFFC algebraic factoring (`refactor_mffc`):
    //    y = (a & b & c & d & e & f) | (a & b & c & d & e & ~f) == a & b & c & d & e (4 ANDs instead of 11!)
    {
        aig::Aig g;
        std::array<aig::AigLit, 6> x{};
        for (int i = 0; i < 6; ++i) x[i] = g.make_pi();
        auto p5_1 = g.make_and(g.make_and(g.make_and(x[0], x[1]), g.make_and(x[2], x[3])),
                               g.make_and(x[4], x[5]));
        auto p5_2 = g.make_and(g.make_and(g.make_and(x[0], x[1]), g.make_and(x[2], x[3])),
                               g.make_and(x[4], aig::aig_neg(x[5])));
        auto y = g.make_or(p5_1, p5_2);
        // Wrap with an extra redundant OR: y | (x0 & x1 & x2 & x3 & x4)
        g.add_po(y);

        uint32_t refs = 0;
        aig::Aig opt = aig::refactor_mffc(g, &refs);
        NEO_EXPECT(opt.num_ands() <= 4u);
        NEO_EXPECT(opt.num_ands() < g.num_ands());

        // Exhaustive 64-entry truth table check
        auto eval6 = [](const aig::Aig& aig_g, uint32_t mask) {
            std::vector<uint8_t> v(aig_g.num_nodes(), 0);
            for (size_t i = 0; i < aig_g.pis().size(); ++i) {
                v[aig_g.pis()[i]] = static_cast<uint8_t>((mask >> i) & 1u);
            }
            for (uint32_t id = 1; id < aig_g.num_nodes(); ++id) {
                const auto& n = aig_g.node(id);
                if (n.is_pi) continue;
                uint8_t lv = v[aig::aig_var(n.left)] ^ (aig::aig_is_neg(n.left) ? 1u : 0u);
                uint8_t rv = v[aig::aig_var(n.right)] ^ (aig::aig_is_neg(n.right) ? 1u : 0u);
                v[id] = static_cast<uint8_t>(lv & rv);
            }
            return v[aig::aig_var(aig_g.pos()[0])] ^ (aig::aig_is_neg(aig_g.pos()[0]) ? 1u : 0u);
        };
        for (uint32_t m = 0; m < 64u; ++m) {
            NEO_EXPECT_EQ(eval6(g, m), eval6(opt, m));
        }
    }
}
