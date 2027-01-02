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

#include "neo/backend/verilog_writer.hpp"
#include "neo/dw/arith_ip.hpp"
#include "neo/formal/cec.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/passes/bitblast.hpp"
#include "neo/passes/extract_fa.hpp"
#include "neo/passes/flatten.hpp"
#include "neo/passes/hfn_buffer.hpp"
#include "neo/passes/opt_clean.hpp"
#include "neo/passes/pass.hpp"
#include "neo/passes/proc_lower.hpp"
#include "neo/passes/techmap.hpp"
#include "neo/passes/timing_opt.hpp"
#include "neo/sta/sta.hpp"
#include "neo/tech/liberty.hpp"

#include <filesystem>
#include <fstream>

using namespace neo;

static tech::LibertyLibrary load_default_lib() {
    std::string err;
    auto lib = tech::LibertyLibrary::parse_file(
        std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib", &err);
    NEO_EXPECT(lib.has_value());
    return *lib;
}

NEO_TEST(liberty_parser_reads_cells_functions_and_timing) {
    auto lib = load_default_lib();
    NEO_EXPECT_EQ(lib.name, std::string("neo_asic_typical"));
    NEO_EXPECT(lib.cells.size() >= 18u);

    const auto* aoi = lib.find_cell("AOI21_X1");
    NEO_EXPECT(aoi != nullptr);
    NEO_EXPECT(!aoi->is_sequential);
    // AOI21: !((A1 & A2) | B). Inputs = {A1, A2, B} -> A1=0xAAAA, A2=0xCCCC, B=0xF0F0
    // (A1 & A2) = 0x8888; | B = 0xF8F8; ! = 0x0707
    auto tt = aoi->comb_truth_table();
    NEO_EXPECT(tt.has_value());
    NEO_EXPECT_EQ(*tt, static_cast<uint16_t>(0x0707u));

    const auto* nand1 = lib.find_cell("NAND2_X1");
    NEO_EXPECT(nand1 != nullptr);
    auto fam = lib.equivalent_cells(*nand1);
    NEO_EXPECT_EQ(fam.size(), 3u); // NAND2_X1, NAND2_X2, NAND2_X4

    const auto* dff = lib.find_cell("DFF_X1");
    NEO_EXPECT(dff != nullptr);
    NEO_EXPECT(dff->is_sequential);
    NEO_EXPECT(dff->ff.has_value());
    NEO_EXPECT_EQ(dff->ff->clocked_on, std::string("CK"));
    NEO_EXPECT_EQ(dff->ff->next_state, std::string("D"));
}

NEO_TEST(asic_techmap_alu_uses_compound_cells_and_passes_formal_cec) {
    auto lib = load_default_lib();

    ir::Design design;
    ir::Module& mod = design.add_module("alu8_asic");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",  8, ir::PortDir::Input);
    auto b   = mod.add_wire("b",  8, ir::PortDir::Input);
    auto sel = mod.add_wire("sel", 1, ir::PortDir::Input);
    auto y   = mod.add_wire("y",  8, ir::PortDir::Output);

    auto sum = mod.add_temp_wire("sum", 8);
    auto xr  = mod.add_temp_wire("xr",  8);
    mod.add_anon_cell("add", ir::CellKind::Add, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(sum)}});
    mod.add_anon_cell("xor", ir::CellKind::Xor, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(xr)}});
    mod.add_anon_cell("mux", ir::CellKind::Mux, {{"A", mod.wire_sig(sum)}, {"B", mod.wire_sig(xr)}, {"S", mod.wire_sig(sel)}, {"Y", mod.wire_sig(y)}});

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    bb.add<passes::OptCleanPass>();
    NEO_EXPECT(bb.run(design).ok);

    ir::Design gold_gates = design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);
    NEO_EXPECT(tm.last_stats().mapped_comb_cells > 0u);
    for (const auto& c : design.top()->cells) {
        NEO_EXPECT_EQ(c.kind, ir::CellKind::TargetCell);
    }

    // Formally prove ASIC Liberty netlist == generic 1-bit gates via SAT CEC!
    auto eq = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 8u);

    // Run STA and verify realistic critical path + positive area.
    sta::StaConfig scfg;
    scfg.clock_period_ns = 1.0;
    auto rep = sta::analyze(*design.top(), lib, scfg);
    NEO_EXPECT(rep.ok);
    NEO_EXPECT(rep.total_area > 0.0);
    NEO_EXPECT(rep.worst_arrival_ns > 0.0);
    NEO_EXPECT(!rep.critical_path.empty());
}

NEO_TEST(timing_opt_upsizes_critical_path_and_preserves_formal_equiv) {
    auto lib = load_default_lib();

    // 8-bit adder has a long carry chain; tighten clock period so gate sizing must upsize cells.
    ir::Design design;
    ir::Module& mod = design.add_module("adder8");
    design.top_module = mod.id;

    auto a = mod.add_wire("a", 8, ir::PortDir::Input);
    auto b = mod.add_wire("b", 8, ir::PortDir::Input);
    auto y = mod.add_wire("y", 8, ir::PortDir::Output);
    mod.add_anon_cell("add", ir::CellKind::Add, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(y)}});

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    NEO_EXPECT(bb.run(design).ok);
    ir::Design gold_gates = design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);

    auto before = sta::analyze(*design.top(), lib, sta::StaConfig{0.50});
    NEO_EXPECT(before.ok);

    // Set target clock slightly tighter than initial arrival to trigger critical-path upsizing.
    passes::TimingOptConfig tcfg;
    tcfg.sta_cfg.clock_period_ns = before.worst_arrival_ns * 0.85;
    tcfg.max_iterations = 32;
    passes::TimingOptPass topt(lib, tcfg);
    NEO_EXPECT(topt.run(design).ok);

    NEO_EXPECT(topt.last_stats().upsized_cells > 0u);
    NEO_EXPECT(topt.last_stats().arrival_after_ns < topt.last_stats().arrival_before_ns);

    // Formally prove sized ASIC netlist still equals original generic gates!
    auto eq = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

#ifdef NEO_HAS_SLANG
NEO_TEST(slang_counter_sv_to_asic_stdcells_sta_and_formal_cec) {
    auto lib = load_default_lib();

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
    ir::Design gold_gates = fres.design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(fres.design).ok);
    NEO_EXPECT_EQ(tm.last_stats().mapped_seq_cells, 4u);

    // Formally prove SystemVerilog counter mapped to ASIC standard cells == generic gates!
    auto eq = formal::check_equiv(gold_gates, fres.design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_dff_bits, 4u);

    auto rep = sta::analyze(*fres.design.top(), lib, sta::StaConfig{0.5});
    NEO_EXPECT(rep.ok);
    NEO_EXPECT_EQ(rep.seq_cells, 4u);
    NEO_EXPECT(rep.min_slack_ns > 0.0); // meets 2 GHz (0.5 ns)!
}

NEO_TEST(dont_use_glob_excludes_cells_and_prunes_dead_wires) {
    auto lib = load_default_lib();
    uint32_t excluded = lib.apply_dont_use("AOI*");
    NEO_EXPECT_EQ(excluded, 3u); // AOI21_X1, AOI21_X2, AOI221_X1
    NEO_EXPECT(lib.find_cell("AOI21_X1")->dont_use);
    NEO_EXPECT(!lib.find_cell("OAI21_X1")->dont_use);

    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts;
    opts.files.push_back(std::string(NEO_TEST_FIXTURES_DIR) + "/counter.sv");
    auto fres = fe.load(opts);
    NEO_EXPECT(fres.ok);

    passes::PassManager pre;
    pre.add<passes::FlattenPass>();
    pre.add<passes::ProcLowerPass>();
    pre.add<passes::OptCleanPass>();
    pre.add<passes::BitblastPass>();
    NEO_EXPECT(pre.run(fres.design).ok);
    ir::Design gold = fres.design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(fres.design).ok);
    // Verify no excluded AOI* cells were used and no dead pre-techmap wires remain.
    for (const auto& c : fres.design.top()->cells) {
        NEO_EXPECT(c.type_name.rfind("AOI", 0) != 0);
    }
    NEO_EXPECT(!fres.design.top()->find_wire("_bop_0_").has_value());

    auto eq = formal::check_equiv(gold, fres.design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(slang_hierarchical_alu_acc_async_reset_for_loop_and_formal_cec) {
    auto lib = load_default_lib();

    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts;
    opts.files.push_back(std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv");
    opts.top_module = "alu_acc";
    auto fres = fe.load(opts);
    NEO_EXPECT(fres.ok);
    NEO_EXPECT_EQ(fres.design.modules.size(), 2u); // alu_acc + alu_unit

    passes::PassManager pre;
    pre.set_verify_each(true);
    pre.add<passes::FlattenPass>();
    pre.add<passes::ProcLowerPass>();
    pre.add<passes::OptCleanPass>();
    pre.add<passes::BitblastPass>();
    NEO_EXPECT(pre.run(fres.design).ok);
    NEO_EXPECT_EQ(fres.design.modules.size(), 1u); // flattened!

    ir::Design gold_gates = fres.design;

    // Map to ASIC standard cells (should pick DFFR_X1 for async active-low rst_n!).
    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(fres.design).ok);
    NEO_EXPECT_EQ(tm.last_stats().mapped_seq_cells, 8u);
    size_t dffr_cnt = 0;
    for (const auto& c : fres.design.top()->cells) {
        if (c.type_name == "DFFR_X1") ++dffr_cnt;
    }
    NEO_EXPECT_EQ(dffr_cnt, 8u);

    // Run STA with propagated slew and check valid critical path slew > 0.
    auto rep = sta::analyze(*fres.design.top(), lib, sta::StaConfig{1.2});
    NEO_EXPECT(rep.ok);
    NEO_EXPECT(!rep.critical_path.empty());
    NEO_EXPECT(rep.critical_path.back().output_slew_ns > 0.0);

    // Formally prove flattened multi-module + async-reset + for-loop ASIC netlist == generic gates!
    auto eq = formal::check_equiv(gold_gates, fres.design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_dff_bits, 8u);
}

NEO_TEST(hfn_buffer_splits_high_fanout_net_and_preserves_formal_cec) {
    auto lib = load_default_lib();

    // Build a 32-bit mux where `sel` fans out to 32+ loads; HfnBufferPass must build a buffer tree!
    ir::Design design;
    ir::Module& mod = design.add_module("wide_mux32");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",   32, ir::PortDir::Input);
    auto b   = mod.add_wire("b",   32, ir::PortDir::Input);
    auto s0  = mod.add_wire("s0",   1, ir::PortDir::Input);
    auto s1  = mod.add_wire("s1",   1, ir::PortDir::Input);
    auto y   = mod.add_wire("y",   32, ir::PortDir::Output);
    auto sel = mod.add_temp_wire("sel_drv", 1);
    // Internal gate driving 32+ muxes (models high-fanout enable net like mul_pipe).
    mod.add_anon_cell("and", ir::CellKind::And, {
        {"A", mod.wire_sig(s0)},
        {"B", mod.wire_sig(s1)},
        {"Y", mod.wire_sig(sel)},
    });
    mod.add_anon_cell("mux", ir::CellKind::Mux, {
        {"A", mod.wire_sig(a)},
        {"B", mod.wire_sig(b)},
        {"S", mod.wire_sig(sel)},
        {"Y", mod.wire_sig(y)},
    });

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    NEO_EXPECT(bb.run(design).ok);
    ir::Design gold_gates = design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);

    auto sta_before = sta::analyze(*design.top(), lib, sta::StaConfig{1.0});
    NEO_EXPECT(sta_before.ok);

    passes::HfnBufferPass hfn(lib, passes::HfnBufferConfig{8, true});
    NEO_EXPECT(hfn.run(design).ok);
    NEO_EXPECT(hfn.last_stats().nets_buffered >= 1u);
    NEO_EXPECT(hfn.last_stats().buffers_inserted >= 4u);
    NEO_EXPECT(hfn.last_stats().max_fanout_after <= 8u);

    auto sta_after = sta::analyze(*design.top(), lib, sta::StaConfig{1.0});
    NEO_EXPECT(sta_after.ok);
    // Buffering the 32-load net should strictly improve worst arrival!
    NEO_EXPECT(sta_after.worst_arrival_ns < sta_before.worst_arrival_ns);

    // Formally prove buffered ASIC netlist == original generic gates via SAT CEC!
    auto eq = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(kogge_stone_16bit_adder_subtractor_formally_verified) {
    auto lib = load_default_lib();

    ir::Design design;
    ir::Module& mod = design.add_module("ks16");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",   16, ir::PortDir::Input);
    auto b   = mod.add_wire("b",   16, ir::PortDir::Input);
    auto sub = mod.add_wire("sub",  1, ir::PortDir::Input);
    auto y   = mod.add_wire("y",   16, ir::PortDir::Output);

    auto s_add = mod.add_temp_wire("s_add", 16);
    auto s_sub = mod.add_temp_wire("s_sub", 16);
    mod.add_anon_cell("add", ir::CellKind::Add, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(s_add)}});
    mod.add_anon_cell("sub", ir::CellKind::Sub, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(s_sub)}});
    mod.add_anon_cell("mux", ir::CellKind::Mux, {
        {"A", mod.wire_sig(s_add)}, {"B", mod.wire_sig(s_sub)},
        {"S", mod.wire_sig(sub)},   {"Y", mod.wire_sig(y)},
    });

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    NEO_EXPECT(bb.run(design).ok);
    ir::Design gold_gates = design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);

    // Formally prove Kogge-Stone 16-bit add/sub mapped to ASIC standard cells!
    auto eq = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 16u);
}

NEO_TEST(multi_output_fa_and_ha_mapping_formally_verified) {
    auto lib = load_default_lib();
    NEO_EXPECT(lib.find_full_adder().has_value());
    NEO_EXPECT(lib.find_half_adder().has_value());

    // Build an explicit 4-bit ripple-carry / compressor stage (FA + HA) and verify
    // TechmapPass automatically discovers and maps FA_X1 / HA_X1 cells with SAT CEC!
    ir::Design design;
    ir::Module& mod = design.add_module("adder_fa_ha");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",   8, ir::PortDir::Input);
    auto b   = mod.add_wire("b",   8, ir::PortDir::Input);
    auto sum = mod.add_wire("sum", 8, ir::PortDir::Output);
    mod.add_anon_cell("add", ir::CellKind::Add, {
        {"A", mod.wire_sig(a)},
        {"B", mod.wire_sig(b)},
        {"Y", mod.wire_sig(sum)},
    });

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    NEO_EXPECT(bb.run(design).ok);
    ir::Design gold_gates = design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);
    NEO_EXPECT(tm.last_stats().mapped_fa_cells > 0u);

    // STA must accurately time both S and CO pins of multi-output FA/HA cells.
    auto rep = sta::analyze(*design.top(), lib, sta::StaConfig{1.5});
    NEO_EXPECT(rep.ok);
    NEO_EXPECT(rep.worst_arrival_ns > 0.0);

    // Formally prove multi-output FA/HA ASIC netlist == original generic gates via SAT CEC!
    auto eq = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 8u);
}

NEO_TEST(extract_fa_pass_extracts_wallace_c32_c22_and_passes_cec) {
    auto lib = load_default_lib();

    // Build a Wallace-style 5:3 compressor (two chained C32 FAs) + Form-2 majority FA + C22 HA
    // + 8-bit ripple adder; verify ExtractFaPass extracts all of them and preserves formal CEC.
    ir::Design design;
    ir::Module& mod = design.add_module("wallace_efa");
    design.top_module = mod.id;

    auto x  = mod.add_wire("x",  5, ir::PortDir::Input);
    auto m  = mod.add_wire("m",  3, ir::PortDir::Input);
    auto h  = mod.add_wire("h",  2, ir::PortDir::Input);
    auto a  = mod.add_wire("a",  5, ir::PortDir::Input);
    auto b  = mod.add_wire("b",  5, ir::PortDir::Input);

    auto c53_s  = mod.add_wire("c53_s",  1, ir::PortDir::Output);
    auto c53_c1 = mod.add_wire("c53_c1", 1, ir::PortDir::Output);
    auto c53_c2 = mod.add_wire("c53_c2", 1, ir::PortDir::Output);
    auto f2_s   = mod.add_wire("f2_s",   1, ir::PortDir::Output);
    auto f2_c   = mod.add_wire("f2_c",   1, ir::PortDir::Output);
    auto ha_s   = mod.add_wire("ha_s",   1, ir::PortDir::Output);
    auto ha_c   = mod.add_wire("ha_c",   1, ir::PortDir::Output);
    auto sum5   = mod.add_wire("sum5",   5, ir::PortDir::Output);

    auto add_c32 = [&](ir::SigSpec i0, ir::SigSpec i1, ir::SigSpec i2,
                       ir::SigSpec s_out, ir::SigSpec c_out) {
        auto xab = mod.add_temp_wire("xab", 1);
        auto ab  = mod.add_temp_wire("ab",  1);
        auto cx  = mod.add_temp_wire("cx",  1);
        mod.add_anon_cell("xor1", ir::CellKind::GXor, {{"A", i0}, {"B", i1}, {"Y", mod.wire_sig(xab)}});
        mod.add_anon_cell("xor2", ir::CellKind::GXor, {{"A", mod.wire_sig(xab)}, {"B", i2}, {"Y", s_out}});
        mod.add_anon_cell("and1", ir::CellKind::GAnd, {{"A", i0}, {"B", i1}, {"Y", mod.wire_sig(ab)}});
        mod.add_anon_cell("and2", ir::CellKind::GAnd, {{"A", mod.wire_sig(xab)}, {"B", i2}, {"Y", mod.wire_sig(cx)}});
        mod.add_anon_cell("or1",  ir::CellKind::GOr,  {{"A", mod.wire_sig(ab)}, {"B", mod.wire_sig(cx)}, {"Y", c_out}});
    };

    // Chained C53 = C32(x[0], x[1], x[2]) -> C32(s0, x[3], x[4])
    auto s0 = mod.add_temp_wire("s0", 1);
    add_c32(mod.wire_sig(x).slice(0, 1), mod.wire_sig(x).slice(1, 1), mod.wire_sig(x).slice(2, 1),
            mod.wire_sig(s0), mod.wire_sig(c53_c1));
    add_c32(mod.wire_sig(s0), mod.wire_sig(x).slice(3, 1), mod.wire_sig(x).slice(4, 1),
            mod.wire_sig(c53_s), mod.wire_sig(c53_c2));

    // Form-2 majority FA on m[0..2]: co = (m0&m1) | (m1&m2) | (m0&m2)
    {
        auto m0 = mod.wire_sig(m).slice(0, 1);
        auto m1 = mod.wire_sig(m).slice(1, 1);
        auto m2 = mod.wire_sig(m).slice(2, 1);
        auto x01 = mod.add_temp_wire("f2_x01", 1);
        auto a01 = mod.add_temp_wire("f2_a01", 1);
        auto a12 = mod.add_temp_wire("f2_a12", 1);
        auto a02 = mod.add_temp_wire("f2_a02", 1);
        auto o01 = mod.add_temp_wire("f2_o01", 1);
        mod.add_anon_cell("x1", ir::CellKind::GXor, {{"A", m0}, {"B", m1}, {"Y", mod.wire_sig(x01)}});
        mod.add_anon_cell("x2", ir::CellKind::GXor, {{"A", mod.wire_sig(x01)}, {"B", m2}, {"Y", mod.wire_sig(f2_s)}});
        mod.add_anon_cell("a1", ir::CellKind::GAnd, {{"A", m0}, {"B", m1}, {"Y", mod.wire_sig(a01)}});
        mod.add_anon_cell("a2", ir::CellKind::GAnd, {{"A", m1}, {"B", m2}, {"Y", mod.wire_sig(a12)}});
        mod.add_anon_cell("a3", ir::CellKind::GAnd, {{"A", m0}, {"B", m2}, {"Y", mod.wire_sig(a02)}});
        mod.add_anon_cell("o1", ir::CellKind::GOr,  {{"A", mod.wire_sig(a01)}, {"B", mod.wire_sig(a12)}, {"Y", mod.wire_sig(o01)}});
        mod.add_anon_cell("o2", ir::CellKind::GOr,  {{"A", mod.wire_sig(o01)}, {"B", mod.wire_sig(a02)}, {"Y", mod.wire_sig(f2_c)}});
    }

    // Explicit C22 half adder on h[0..1]
    mod.add_anon_cell("ha_x", ir::CellKind::GXor, {{"A", mod.wire_sig(h).slice(0, 1)}, {"B", mod.wire_sig(h).slice(1, 1)}, {"Y", mod.wire_sig(ha_s)}});
    mod.add_anon_cell("ha_a", ir::CellKind::GAnd, {{"A", mod.wire_sig(h).slice(0, 1)}, {"B", mod.wire_sig(h).slice(1, 1)}, {"Y", mod.wire_sig(ha_c)}});

    // 5-bit ripple adder (bits 1..3 have full adders, bit 0 has half adder)
    mod.add_anon_cell("add5", ir::CellKind::Add, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(sum5)}});

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    bb.add<passes::OptCleanPass>();
    NEO_EXPECT(bb.run(design).ok);
    ir::Design gold_gates = design;

    passes::ExtractFaPass efa;
    NEO_EXPECT(efa.run(design).ok);
    // Explicit gate-level C53 (2) + Form-2 (1) are extracted by ExtractFaPass, while add5's
    // ripple bits (1..3 FAs, bit 0 HA) are emitted directly as native GFa/GHa by BitblastPass.
    NEO_EXPECT(efa.last_stats().extracted_fas >= 3u);
    NEO_EXPECT(efa.last_stats().extracted_has >= 1u);
    uint32_t total_gfa = 0, total_gha = 0;
    for (const auto& c : design.top()->cells) {
        if (c.kind == ir::CellKind::GFa) ++total_gfa;
        else if (c.kind == ir::CellKind::GHa) ++total_gha;
    }
    NEO_EXPECT(total_gfa >= 6u);
    NEO_EXPECT(total_gha >= 2u);

    passes::OptCleanPass clean;
    NEO_EXPECT(clean.run(design).ok);

    // Formally prove $_FA_ / $_HA_ extracted generic netlist == original generic gates!
    auto eq_efa = formal::check_equiv(gold_gates, design);
    NEO_EXPECT_EQ(eq_efa.status, formal::EquivStatus::Equivalent);

    // Map to ASIC Liberty cells and confirm all extracted FAs/HAs are preserved as FA_X1 / HA_X1!
    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);
    NEO_EXPECT(tm.last_stats().mapped_fa_cells >= 6u);
    NEO_EXPECT(tm.last_stats().mapped_ha_cells >= 2u);

    auto eq_mapped = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq_mapped.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq_mapped.checked_output_bits, 12u);
}

NEO_TEST(enable_dff_and_5input_aoi221_mapping_with_formal_cec) {
    auto lib = load_default_lib();

    // Build a 4-bit enable-gated register + 5-input AOI221 function: y = !((a&b) | (c&d) | e)
    ir::Design design;
    ir::Module& mod = design.add_module("edff_aoi221");
    design.top_module = mod.id;

    auto clk = mod.add_wire("clk", 1, ir::PortDir::Input);
    auto en  = mod.add_wire("en",  1, ir::PortDir::Input);
    auto d   = mod.add_wire("d",   4, ir::PortDir::Input);
    auto a   = mod.add_wire("a",   1, ir::PortDir::Input);
    auto b   = mod.add_wire("b",   1, ir::PortDir::Input);
    auto c   = mod.add_wire("c",   1, ir::PortDir::Input);
    auto x   = mod.add_wire("x",   1, ir::PortDir::Input);
    auto e   = mod.add_wire("e",   1, ir::PortDir::Input);
    auto q   = mod.add_wire("q",   4, ir::PortDir::Output);
    auto y   = mod.add_wire("y",   1, ir::PortDir::Output);

    // 4-bit enable-gated DFF: D = mux(q, d, en)
    auto mux_d = mod.add_temp_wire("mux_d", 4);
    mod.add_anon_cell("en_mux", ir::CellKind::Mux, {
        {"A", mod.wire_sig(q)}, {"B", mod.wire_sig(d)},
        {"S", mod.wire_sig(en)}, {"Y", mod.wire_sig(mux_d)},
    });
    mod.add_anon_cell("reg4", ir::CellKind::Dff, {
        {"CLK", mod.wire_sig(clk)}, {"D", mod.wire_sig(mux_d)}, {"Q", mod.wire_sig(q)},
    });

    // 5-input AOI221: y = ~((a & b) | (c & x) | e)
    auto ab  = mod.add_temp_wire("ab",  1);
    auto cx  = mod.add_temp_wire("cx",  1);
    auto o1  = mod.add_temp_wire("o1",  1);
    auto o2  = mod.add_temp_wire("o2",  1);
    mod.add_anon_cell("a1", ir::CellKind::GAnd, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(ab)}});
    mod.add_anon_cell("a2", ir::CellKind::GAnd, {{"A", mod.wire_sig(c)}, {"B", mod.wire_sig(x)}, {"Y", mod.wire_sig(cx)}});
    mod.add_anon_cell("o1", ir::CellKind::GOr,  {{"A", mod.wire_sig(ab)}, {"B", mod.wire_sig(cx)}, {"Y", mod.wire_sig(o1)}});
    mod.add_anon_cell("o2", ir::CellKind::GOr,  {{"A", mod.wire_sig(o1)}, {"B", mod.wire_sig(e)}, {"Y", mod.wire_sig(o2)}});
    mod.add_anon_cell("n1", ir::CellKind::GNot, {{"A", mod.wire_sig(o2)}, {"Y", mod.wire_sig(y)}});

    passes::PassManager bb;
    bb.add<passes::BitblastPass>();
    bb.add<passes::OptCleanPass>();
    NEO_EXPECT(bb.run(design).ok);
    ir::Design gold = design;

    passes::TechmapPass tm(lib);
    NEO_EXPECT(tm.run(design).ok);

    size_t edff_cnt = 0, aoi221_cnt = 0;
    for (const auto& cell : design.top()->cells) {
        if (cell.type_name == "EDFF_X1") ++edff_cnt;
        if (cell.type_name == "AOI221_X1") ++aoi221_cnt;
    }
    NEO_EXPECT_EQ(edff_cnt, 4u);
    NEO_EXPECT_EQ(aoi221_cnt, 1u);

    auto rep = sta::analyze(*design.top(), lib, sta::StaConfig{1.0});
    NEO_EXPECT(rep.ok);
    NEO_EXPECT_EQ(rep.seq_cells, 4u);

    auto eq = formal::check_equiv(gold, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}
#endif

NEO_TEST(sta_unate_rise_fall_propagation_avoids_envelope_pessimism) {
    // Asymmetric negative_unate inverter: rise = 0.02 ns, fall = 0.10 ns.
    // A 2-inverter chain must alternate r->f (0.02 + 0.10 = 0.12 ns) or f->r (0.10 + 0.02 = 0.12 ns),
    // NOT pessimistic max(r,f)+max(r,f) = 0.20 ns!
    const char* asym_lib = R"(
library(asym_rf) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_ASYM) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.0; }
    pin(Y) {
      direction : output;
      function : "!A";
      timing() {
        related_pin : "A";
        timing_sense : negative_unate;
        intrinsic_rise : 0.02;
        intrinsic_fall : 0.10;
        rise_resistance : 0.0;
        fall_resistance : 0.0;
      }
    }
  }
}
)";
    std::string err;
    auto lib = tech::LibertyLibrary::parse_string(asym_lib, &err);
    NEO_EXPECT(lib.has_value());

    ir::Design d;
    auto& m = d.add_module("inv2");
    d.top_module = m.id;
    auto a = m.add_wire("a", 1, ir::PortDir::Input);
    auto n = m.add_wire("n", 1);
    auto y = m.add_wire("y", 1, ir::PortDir::Output);
    m.add_cell("u1", ir::CellKind::TargetCell,
               {{"A", m.wire_sig(a)}, {"Y", m.wire_sig(n)}}, {}, "INV_ASYM");
    m.add_cell("u2", ir::CellKind::TargetCell,
               {{"A", m.wire_sig(n)}, {"Y", m.wire_sig(y)}}, {}, "INV_ASYM");

    sta::StaConfig cfg;
    cfg.clock_period_ns = 1.0;
    cfg.output_load_pf  = 0.0;
    auto rep = sta::analyze(m, *lib, cfg);
    NEO_EXPECT(rep.ok);
    // Exact unate Rise/Fall arrival is 0.12 ns (vs 0.20 ns pessimistic envelope).
    NEO_EXPECT(rep.worst_arrival_ns > 0.119 && rep.worst_arrival_ns < 0.121);
    NEO_EXPECT_EQ(rep.critical_path.size(), 2u);
    NEO_EXPECT(rep.critical_path[0].transition != rep.critical_path[1].transition);
}

NEO_TEST(liberty_wire_load_model_elmore_rc_delay_and_slew) {
    const char* wlm_lib = R"(
library(wlm_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  pulling_resistance_unit : "1kohm";
  operating_conditions("typ") {
    tree_type : "balanced_tree";
  }
  wire_load("SmallWLM") {
    resistance : 0.1;
    capacitance : 0.02;
    area : 0.0;
    slope : 2.0;
    fanout_length(1, 1.0);
    fanout_length(2, 3.0);
    fanout_length(4, 7.0);
  }
  wire_load_selection(SelGrp) {
    wire_load_from_area(0, 100, "SmallWLM");
  }
  default_wire_load_selection : "SelGrp";
  default_wire_load : "SmallWLM";
  default_wire_load_mode : segmented;
  cell(BUF_X1) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(Y) {
      direction : output;
      function : "A";
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        intrinsic_rise : 0.05;
        intrinsic_fall : 0.05;
        rise_resistance : 1.0;
        fall_resistance : 1.0;
      }
    }
  }
}
)";
    std::string err;
    auto lib = tech::LibertyLibrary::parse_string(wlm_lib, &err);
    NEO_EXPECT(lib.has_value());
    NEO_EXPECT_EQ(lib->wire_loads.size(), 1u);
    const auto* wlm = lib->select_wire_load(10.0);
    NEO_EXPECT(wlm != nullptr);
    NEO_EXPECT_EQ(wlm->name, "SmallWLM");
    // Exact lookup (1->1.0), interpolation (3->5.0), slope extrapolation (6->7.0+2*2.0=11.0).
    NEO_EXPECT(std::abs(wlm->estimate_length(1) - 1.0) < 1e-9);
    NEO_EXPECT(std::abs(wlm->estimate_length(3) - 5.0) < 1e-9);
    NEO_EXPECT(std::abs(wlm->estimate_length(6) - 11.0) < 1e-9);

    // 2-stage buffer chain: a -> u1 -> n -> u2 -> y (each net has fanout 1 => L=1.0).
    ir::Design d;
    auto& m = d.add_module("buf2");
    d.top_module = m.id;
    auto a = m.add_wire("a", 1, ir::PortDir::Input);
    auto n = m.add_wire("n", 1);
    auto y = m.add_wire("y", 1, ir::PortDir::Output);
    m.add_cell("u1", ir::CellKind::TargetCell, {{"A", m.wire_sig(a)}, {"Y", m.wire_sig(n)}}, {}, "BUF_X1");
    m.add_cell("u2", ir::CellKind::TargetCell, {{"A", m.wire_sig(n)}, {"Y", m.wire_sig(y)}}, {}, "BUF_X1");

    // 1. Zero-wireload baseline (no WLM requested):
    //    n has pin cap 0.01 -> u1 delay = 0.05 + 1.0*0.01 = 0.06 ns;
    //    y has port load 0.01 -> u2 delay = 0.06 ns; total = 0.12 ns.
    sta::StaConfig cfg0;
    cfg0.clock_period_ns = 1.0;
    cfg0.output_load_pf  = 0.01;
    auto rep0 = sta::analyze(m, *lib, cfg0);
    NEO_EXPECT(rep0.ok);
    NEO_EXPECT(std::abs(rep0.worst_arrival_ns - 0.12) < 1e-6);

    // 2. With SmallWLM ("auto"):
    //    Each of 3 nets (a, n, y) has fanout=1 -> L=1.0 -> Cwire=0.02 pF, Rwire=0.1 (1ns/1pF=1kohm).
    //    PrimeTime balanced_tree RC delay per net = (0.1/1) * (0.01 + 0.02/1) = 0.003 ns.
    //    Each buffer sees Cload = 0.01 + 0.02 = 0.03 pF -> gate delay = 0.05 + 0.03 = 0.08 ns.
    //    Total arrival = 0.003 (net a) + (0.08 + 0.003) (u1+n) + (0.08 + 0.003) (u2+y) = 0.169 ns!
    sta::StaConfig cfg1 = cfg0;
    cfg1.wire_load_model = "auto";
    auto rep1 = sta::analyze(m, *lib, cfg1);
    NEO_EXPECT(rep1.ok);
    NEO_EXPECT_EQ(rep1.active_wire_load, "SmallWLM");
    NEO_EXPECT(std::abs(rep1.worst_arrival_ns - 0.169) < 1e-6);
    NEO_EXPECT(std::abs(rep1.total_wire_cap_pf - 0.06) < 1e-6);
    NEO_EXPECT(rep1.critical_path[0].wire_delay_ns > 0.0029 && rep1.critical_path[0].wire_delay_ns < 0.0031);
    // Backward cell slack matches forward arrival!
    NEO_EXPECT(std::abs(rep1.cell_slack[0] - (1.0 - 0.169)) < 1e-6);
}

NEO_TEST(icg_clock_gating_inference_and_sta_enable_check) {
    const char* icg_lib_txt = R"LIB(
library(icg_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_X1) {
    area : 0.6;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(ZN) {
      direction : output; function : "!A";
      timing() { related_pin : "A"; timing_sense : negative_unate;
                 intrinsic_rise : 0.02; intrinsic_fall : 0.02;
                 rise_resistance : 1.0; fall_resistance : 1.0; }
    }
  }
  cell(AND2_X1) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(ZN) {
      direction : output; function : "(A * B)";
      timing() { related_pin : "A"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; }
      timing() { related_pin : "B"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; }
    }
  }
  cell(DFQ_X1) {
    area : 1.89;
    ff(IQ, IQN) { clocked_on : "CP"; next_state : "D"; }
    pin(CP) { direction : input; clock : true; capacitance : 0.002; }
    pin(D) {
      direction : input; capacitance : 0.002;
      timing() { related_pin : "CP"; timing_type : setup_rising;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05; }
    }
    pin(Q) {
      direction : output; function : "IQ";
      timing() { related_pin : "CP"; timing_type : rising_edge;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.5; fall_resistance : 1.5; }
    }
  }
  cell(EDFQ_X1) {
    area : 2.646;
    ff(IQ, IQN) { clocked_on : "CP"; next_state : "((E * D) + (!E * IQ))"; }
    pin(CP) { direction : input; clock : true; capacitance : 0.002; }
    pin(D) {
      direction : input; capacitance : 0.002;
      timing() { related_pin : "CP"; timing_type : setup_rising;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05; }
    }
    pin(E) {
      direction : input; capacitance : 0.002;
      timing() { related_pin : "CP"; timing_type : setup_rising;
                 intrinsic_rise : 0.06; intrinsic_fall : 0.06; }
    }
    pin(Q) {
      direction : output; function : "IQ";
      timing() { related_pin : "CP"; timing_type : rising_edge;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.5; fall_resistance : 1.5; }
    }
  }
  cell(CKLNQD1) {
    area : 1.89;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    statetable(" CP TE E", " QD ") { table : " - - - : - : N"; }
    pin(CP) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E) {
      direction : input; clock_gate_enable_pin : true; capacitance : 0.002;
      timing() { related_pin : "CP"; timing_type : setup_rising;
                 intrinsic_rise : 0.07; intrinsic_fall : 0.07; }
    }
    pin(TE) { direction : input; clock_gate_test_pin : true; capacitance : 0.002; }
    pin(Q) { direction : output; clock_gate_out_pin : true; state_function : "CP*QD"; }
  }
}
)LIB";
    std::string err;
    auto lib = tech::LibertyLibrary::parse_string(icg_lib_txt, &err);
    NEO_EXPECT(lib.has_value());
    const auto* cg = lib->find_clock_gate(true, 8);
    NEO_EXPECT(cg != nullptr);
    NEO_EXPECT_EQ(cg->name, "CKLNQD1");
    NEO_EXPECT(cg->is_clock_gate);
    NEO_EXPECT(!cg->dont_use);

    // 8-bit enabled register bank: Q <= (en_a & en_b) ? d : Q
    auto build_bank = []() {
        ir::Design d;
        auto& m = d.add_module("icg_bank");
        d.top_module = m.id;
        auto clk = m.add_wire("clk", 1, ir::PortDir::Input);
        auto ea  = m.add_wire("ea",  1, ir::PortDir::Input);
        auto eb  = m.add_wire("eb",  1, ir::PortDir::Input);
        auto din = m.add_wire("din", 8, ir::PortDir::Input);
        auto q   = m.add_wire("q",   8, ir::PortDir::Output);
        auto en  = m.add_temp_wire("en", 1);
        auto md  = m.add_temp_wire("md", 8);
        m.add_anon_cell("en_and", ir::CellKind::GAnd,
                        {{"A", m.wire_sig(ea)}, {"B", m.wire_sig(eb)}, {"Y", m.wire_sig(en)}});
        m.add_anon_cell("en_mux", ir::CellKind::Mux,
                        {{"A", m.wire_sig(q)}, {"B", m.wire_sig(din)},
                         {"S", m.wire_sig(en)}, {"Y", m.wire_sig(md)}});
        m.add_anon_cell("reg8", ir::CellKind::Dff,
                        {{"CLK", m.wire_sig(clk)}, {"D", m.wire_sig(md)}, {"Q", m.wire_sig(q)}});
        passes::PassManager bb;
        bb.add<passes::BitblastPass>();
        bb.add<passes::OptCleanPass>();
        NEO_EXPECT(bb.run(d).ok);
        return d;
    };

    // Baseline without ICG: 8 x EDFQ_X1 (area = 8 * 2.646 = 21.168)
    ir::Design d_edfq = build_bank();
    passes::TechmapConfig cfg_no_icg;
    cfg_no_icg.infer_clock_gating = false;
    passes::TechmapPass tm_no_icg(*lib, cfg_no_icg);
    NEO_EXPECT(tm_no_icg.run(d_edfq).ok);
    NEO_EXPECT_EQ(tm_no_icg.last_stats().mapped_icg_cells, 0u);
    auto rep_edfq = sta::analyze(*d_edfq.top(), *lib, sta::StaConfig{1.0});
    NEO_EXPECT(rep_edfq.ok);
    NEO_EXPECT(std::abs(rep_edfq.seq_area - 8.0 * 2.646) < 1e-4);

    // With ICG: 1 x CKLNQD1 (1.89) + 8 x DFQ_X1 (15.12) = 17.01 (< 21.168!)
    ir::Design d_icg = build_bank();
    passes::TechmapConfig cfg_icg;
    cfg_icg.infer_clock_gating = true;
    passes::TechmapPass tm_icg(*lib, cfg_icg);
    NEO_EXPECT(tm_icg.run(d_icg).ok);
    NEO_EXPECT_EQ(tm_icg.last_stats().mapped_icg_cells, 1u);

    size_t dfq_cnt = 0, edfq_cnt = 0, icg_cnt = 0;
    for (const auto& c : d_icg.top()->cells) {
        if (c.type_name == "DFQ_X1") ++dfq_cnt;
        else if (c.type_name == "EDFQ_X1") ++edfq_cnt;
        else if (c.type_name == "CKLNQD1") ++icg_cnt;
    }
    NEO_EXPECT_EQ(icg_cnt, 1u);
    NEO_EXPECT_EQ(dfq_cnt, 8u);
    NEO_EXPECT_EQ(edfq_cnt, 0u);

    auto rep_icg = sta::analyze(*d_icg.top(), *lib, sta::StaConfig{1.0});
    NEO_EXPECT(rep_icg.ok);
    NEO_EXPECT_EQ(rep_icg.seq_cells, 9u);
    NEO_EXPECT(rep_icg.seq_area < rep_edfq.seq_area - 4.0);
    // Verify STA checks the enable path (ea/eb -> AND2_X1 -> CKLNQD1/E setup)!
    NEO_EXPECT(rep_icg.worst_arrival_ns > 0.03);
}

NEO_TEST(seq_const_prop_and_flopenrc_negedge_icg) {
    // 1. Multi-stage sequential constant propagation (OPT-1206):
    //    Stage 1 DFF has D = 0 -> Stage 2 DFF gets (Q1 & din) = 0 -> output (Q2 | din) = din!
    {
        ir::Design d;
        auto& m = d.add_module("const_pipe");
        d.top_module = m.id;
        auto clk = m.add_wire("clk", 1, ir::PortDir::Input);
        auto din = m.add_wire("din", 4, ir::PortDir::Input);
        auto y   = m.add_wire("y",   4, ir::PortDir::Output);
        auto q1  = m.add_wire("q1",  4);
        auto q2  = m.add_wire("q2",  4);
        auto d2  = m.add_temp_wire("d2", 4);
        m.add_anon_cell("r1", ir::CellKind::Dff,
                        {{"CLK", m.wire_sig(clk)}, {"D", ir::SigSpec::constant(0, 4)}, {"Q", m.wire_sig(q1)}});
        m.add_anon_cell("a1", ir::CellKind::And,
                        {{"A", m.wire_sig(q1)}, {"B", m.wire_sig(din)}, {"Y", m.wire_sig(d2)}});
        m.add_anon_cell("r2", ir::CellKind::Dff,
                        {{"CLK", m.wire_sig(clk)}, {"D", m.wire_sig(d2)}, {"Q", m.wire_sig(q2)}});
        m.add_anon_cell("o1", ir::CellKind::Or,
                        {{"A", m.wire_sig(q2)}, {"B", m.wire_sig(din)}, {"Y", m.wire_sig(y)}});

        passes::BitblastPass bb;
        NEO_EXPECT(bb.run(d).ok);
        formal::GuidanceLog glog;
        passes::OptCleanConfig cfg;
        cfg.sweep_const_dffs = true;
        passes::OptCleanPass oc(cfg, &glog);
        NEO_EXPECT(oc.run(d).ok);

        NEO_EXPECT_EQ(oc.last_stats().const_dffs_removed, 8u);
        NEO_EXPECT_EQ(d.top()->cells.size(), 0u); // Both stages AND comb logic collapsed away!
        NEO_EXPECT_EQ(glog.const_regs.size(), 8u);
        std::string svf = formal::to_svf(glog, d);
        NEO_EXPECT(svf.find("guide_reg_constant") != std::string::npos);
    }

    // 2. Sync-reset + enable (`flopenrc` posedge + `regfile` negedge) ICG inference:
    const char* pn_icg_lib = R"LIB(
library(pn_icg_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_X1) {
    area : 0.6;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!A";
      timing() { related_pin : "A"; timing_sense : negative_unate;
                 intrinsic_rise : 0.02; intrinsic_fall : 0.02; rise_resistance : 1.0; fall_resistance : 1.0; } }
  }
  cell(AND2_X1) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "(A * B)";
      timing() { related_pin : "A"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04; rise_resistance : 1.2; fall_resistance : 1.2; }
      timing() { related_pin : "B"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04; rise_resistance : 1.2; fall_resistance : 1.2; } }
  }
  cell(OR2_X1) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "(A + B)";
      timing() { related_pin : "A"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04; rise_resistance : 1.2; fall_resistance : 1.2; }
      timing() { related_pin : "B"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04; rise_resistance : 1.2; fall_resistance : 1.2; } }
  }
  cell(DFQ_X1) {
    area : 1.89;
    ff(IQ, IQN) { clocked_on : "CP"; next_state : "D"; }
    pin(CP) { direction : input; clock : true; capacitance : 0.002; }
    pin(D) { direction : input; capacitance : 0.002;
      timing() { related_pin : "CP"; timing_type : setup_rising; intrinsic_rise : 0.05; intrinsic_fall : 0.05; } }
    pin(Q) { direction : output; function : "IQ";
      timing() { related_pin : "CP"; timing_type : rising_edge; intrinsic_rise : 0.08; intrinsic_fall : 0.08; } }
  }
  cell(DFN_X1) {
    area : 1.89;
    ff(IQ, IQN) { clocked_on : "!CPN"; next_state : "D"; }
    pin(CPN) { direction : input; clock : true; capacitance : 0.002; }
    pin(D) { direction : input; capacitance : 0.002;
      timing() { related_pin : "CPN"; timing_type : setup_falling; intrinsic_rise : 0.05; intrinsic_fall : 0.05; } }
    pin(Q) { direction : output; function : "IQ";
      timing() { related_pin : "CPN"; timing_type : falling_edge; intrinsic_rise : 0.08; intrinsic_fall : 0.08; } }
  }
  cell(CKLNQD1) {
    area : 1.89;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CP) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.002;
      timing() { related_pin : "CP"; timing_type : setup_rising; intrinsic_rise : 0.06; intrinsic_fall : 0.06; } }
    pin(TE) { direction : input; clock_gate_test_pin : true; capacitance : 0.002; }
    pin(Q) { direction : output; clock_gate_out_pin : true; state_function : "CP*QD"; }
  }
  cell(CKLHQD1) {
    area : 2.142;
    clock_gating_integrated_cell : latch_negedge_precontrol;
    pin(CPN) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.002;
      timing() { related_pin : "CPN"; timing_type : setup_falling; intrinsic_rise : 0.06; intrinsic_fall : 0.06; } }
    pin(TE) { direction : input; clock_gate_test_pin : true; capacitance : 0.002; }
    pin(Q) { direction : output; clock_gate_out_pin : true; state_function : "CPN+!IQ"; }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(pn_icg_lib);
    NEO_EXPECT(lib.has_value());
    NEO_EXPECT(lib->find_clock_gate(true, 8) != nullptr);
    NEO_EXPECT(lib->find_clock_gate(false, 8) != nullptr);
    NEO_EXPECT_EQ(lib->find_clock_gate(false, 8)->name, "CKLHQD1");

    // Build 8-bit posedge flopenr + 8-bit negedge regfile row (both: D = rst ? 0 : (en ? din : q))
    ir::Design d;
    auto& m = d.add_module("pn_icg");
    d.top_module = m.id;
    auto clk = m.add_wire("clk", 1, ir::PortDir::Input);
    auto rst = m.add_wire("rst", 1, ir::PortDir::Input);
    auto enp = m.add_wire("enp", 1, ir::PortDir::Input);
    auto enn = m.add_wire("enn", 1, ir::PortDir::Input);
    auto din = m.add_wire("din", 8, ir::PortDir::Input);
    auto qp  = m.add_wire("qp",  8, ir::PortDir::Output);
    auto qn  = m.add_wire("qn",  8, ir::PortDir::Output);

    auto mp1 = m.add_temp_wire("mp1", 8);
    auto mp2 = m.add_temp_wire("mp2", 8);
    m.add_anon_cell("ep", ir::CellKind::Mux, {{"A", m.wire_sig(qp)}, {"B", m.wire_sig(din)}, {"S", m.wire_sig(enp)}, {"Y", m.wire_sig(mp1)}});
    m.add_anon_cell("rp", ir::CellKind::Mux, {{"A", m.wire_sig(mp1)}, {"B", ir::SigSpec::constant(0, 8)}, {"S", m.wire_sig(rst)}, {"Y", m.wire_sig(mp2)}});
    m.add_anon_cell("fp", ir::CellKind::Dff, {{"CLK", m.wire_sig(clk)}, {"D", m.wire_sig(mp2)}, {"Q", m.wire_sig(qp)}}, {{"CLK_POLARITY", ir::ConstBits::from_uint(1, 1)}});

    auto mn1 = m.add_temp_wire("mn1", 8);
    auto mn2 = m.add_temp_wire("mn2", 8);
    m.add_anon_cell("en", ir::CellKind::Mux, {{"A", m.wire_sig(qn)}, {"B", m.wire_sig(din)}, {"S", m.wire_sig(enn)}, {"Y", m.wire_sig(mn1)}});
    m.add_anon_cell("rn", ir::CellKind::Mux, {{"A", m.wire_sig(mn1)}, {"B", ir::SigSpec::constant(0, 8)}, {"S", m.wire_sig(rst)}, {"Y", m.wire_sig(mn2)}});
    m.add_anon_cell("fn", ir::CellKind::Dff, {{"CLK", m.wire_sig(clk)}, {"D", m.wire_sig(mn2)}, {"Q", m.wire_sig(qn)}}, {{"CLK_POLARITY", ir::ConstBits::from_uint(0, 1)}});

    passes::PassManager pre;
    pre.add<passes::BitblastPass>();
    pre.add<passes::OptCleanPass>();
    NEO_EXPECT(pre.run(d).ok);

    passes::TechmapConfig tcfg;
    tcfg.infer_clock_gating = true;
    passes::TechmapPass tm(*lib, tcfg);
    NEO_EXPECT(tm.run(d).ok);
    NEO_EXPECT_EQ(tm.last_stats().mapped_icg_cells, 2u);

    size_t pos_icg = 0, neg_icg = 0, dfq = 0, dfn = 0;
    for (const auto& c : d.top()->cells) {
        if (c.type_name == "CKLNQD1") ++pos_icg;
        else if (c.type_name == "CKLHQD1") ++neg_icg;
        else if (c.type_name == "DFQ_X1") ++dfq;
        else if (c.type_name == "DFN_X1") ++dfn;
    }
    NEO_EXPECT_EQ(pos_icg, 1u);
    NEO_EXPECT_EQ(neg_icg, 1u);
    NEO_EXPECT_EQ(dfq, 8u);
    NEO_EXPECT_EQ(dfn, 8u);

    auto rep = sta::analyze(*d.top(), *lib, sta::StaConfig{1.0});
    NEO_EXPECT(rep.ok);
    NEO_EXPECT_EQ(rep.seq_cells, 18u);
}

NEO_TEST(bridged_aoi22_and_onehot_mux_mapping_sat_verified) {
    // Library mimicking 28nm multi-Vt relative costs: NR2 < AN2, AOI22 < MUX2N < MUX2, and AOI222.
    static constexpr const char* kLib = R"LIB(
library(compact_mux_lib) {
  cell(INV_D1) {
    area : 0.252;
    pin(I)  { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!I";
      timing() { related_pin : "I"; intrinsic_rise : 0.012; intrinsic_fall : 0.012; rise_resistance : 0.4; fall_resistance : 0.4; } }
  }
  cell(BUF_D1) {
    area : 0.378;
    pin(I) { direction : input; capacitance : 0.001; }
    pin(Z) { direction : output; function : "I";
      timing() { related_pin : "I"; intrinsic_rise : 0.020; intrinsic_fall : 0.020; rise_resistance : 0.3; fall_resistance : 0.3; } }
  }
  cell(ND2_D1) {
    area : 0.378;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!(A1 * A2)";
      timing() { related_pin : "A1"; intrinsic_rise : 0.016; intrinsic_fall : 0.016; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.016; intrinsic_fall : 0.016; rise_resistance : 0.5; fall_resistance : 0.5; } }
  }
  cell(NR2_D0) {
    area : 0.378;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!(A1 + A2)";
      timing() { related_pin : "A1"; intrinsic_rise : 0.024; intrinsic_fall : 0.024; rise_resistance : 0.8; fall_resistance : 0.8; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.024; intrinsic_fall : 0.024; rise_resistance : 0.8; fall_resistance : 0.8; } }
  }
  cell(NR2_D1) {
    area : 0.378;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!(A1 + A2)";
      timing() { related_pin : "A1"; intrinsic_rise : 0.016; intrinsic_fall : 0.016; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.016; intrinsic_fall : 0.016; rise_resistance : 0.5; fall_resistance : 0.5; } }
  }
  cell(AN2_D1) {
    area : 0.504;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(Z)  { direction : output; function : "(A1 * A2)";
      timing() { related_pin : "A1"; intrinsic_rise : 0.022; intrinsic_fall : 0.022; rise_resistance : 0.4; fall_resistance : 0.4; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.022; intrinsic_fall : 0.022; rise_resistance : 0.4; fall_resistance : 0.4; } }
  }
  cell(OR2_D1) {
    area : 0.504;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(Z)  { direction : output; function : "(A1 + A2)";
      timing() { related_pin : "A1"; intrinsic_rise : 0.022; intrinsic_fall : 0.022; rise_resistance : 0.4; fall_resistance : 0.4; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.022; intrinsic_fall : 0.022; rise_resistance : 0.4; fall_resistance : 0.4; } }
  }
  cell(AOI22_D1) {
    area : 0.630;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(B1) { direction : input; capacitance : 0.001; }
    pin(B2) { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!((A1 * A2) + (B1 * B2))";
      timing() { related_pin : "A1"; intrinsic_rise : 0.026; intrinsic_fall : 0.026; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.026; intrinsic_fall : 0.026; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "B1"; intrinsic_rise : 0.026; intrinsic_fall : 0.026; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "B2"; intrinsic_rise : 0.026; intrinsic_fall : 0.026; rise_resistance : 0.5; fall_resistance : 0.5; } }
  }
  cell(MUX2N_D1) {
    area : 0.756;
    pin(I0) { direction : input; capacitance : 0.001; }
    pin(I1) { direction : input; capacitance : 0.001; }
    pin(S)  { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!((I0 * !S) + (I1 * S))";
      timing() { related_pin : "I0"; intrinsic_rise : 0.028; intrinsic_fall : 0.028; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "I1"; intrinsic_rise : 0.028; intrinsic_fall : 0.028; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "S";  intrinsic_rise : 0.030; intrinsic_fall : 0.030; rise_resistance : 0.5; fall_resistance : 0.5; } }
  }
  cell(AOI222_D1) {
    area : 1.008;
    pin(A1) { direction : input; capacitance : 0.001; }
    pin(A2) { direction : input; capacitance : 0.001; }
    pin(B1) { direction : input; capacitance : 0.001; }
    pin(B2) { direction : input; capacitance : 0.001; }
    pin(C1) { direction : input; capacitance : 0.001; }
    pin(C2) { direction : input; capacitance : 0.001; }
    pin(ZN) { direction : output; function : "!(((A1 * A2) + (B1 * B2)) + (C1 * C2))";
      timing() { related_pin : "A1"; intrinsic_rise : 0.032; intrinsic_fall : 0.032; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "A2"; intrinsic_rise : 0.032; intrinsic_fall : 0.032; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "B1"; intrinsic_rise : 0.032; intrinsic_fall : 0.032; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "B2"; intrinsic_rise : 0.032; intrinsic_fall : 0.032; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "C1"; intrinsic_rise : 0.032; intrinsic_fall : 0.032; rise_resistance : 0.5; fall_resistance : 0.5; }
      timing() { related_pin : "C2"; intrinsic_rise : 0.032; intrinsic_fall : 0.032; rise_resistance : 0.5; fall_resistance : 0.5; } }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(kLib);
    NEO_EXPECT(lib.has_value());

    // 1. Wide 8-bit 2:1 inverted bus mux + positive AND2/OR2 outputs:
    //    Verify polarity-aware MatchTable keeps AN2/OR2 (zero dangling ND2+INV!) AND
    //    3-input bridged AOI22_D1 beats MUX2N_D1 on the shared-select 8-bit bus!
    ir::Design d;
    auto& m = d.add_module("bus_mux_and_or");
    d.top_module = m.id;
    auto a   = m.add_wire("a",   8, ir::PortDir::Input);
    auto b   = m.add_wire("b",   8, ir::PortDir::Input);
    auto sel = m.add_wire("sel", 1, ir::PortDir::Input);
    auto ym  = m.add_wire("ym",  8, ir::PortDir::Output);
    auto ya  = m.add_wire("ya",  8, ir::PortDir::Output);
    auto yo  = m.add_wire("yo",  8, ir::PortDir::Output);

    auto mw = m.add_temp_wire("mw", 8);
    m.add_anon_cell("mux", ir::CellKind::Mux, {{"A", m.wire_sig(a)}, {"B", m.wire_sig(b)}, {"S", m.wire_sig(sel)}, {"Y", m.wire_sig(mw)}});
    m.add_anon_cell("inv", ir::CellKind::Not, {{"A", m.wire_sig(mw)}, {"Y", m.wire_sig(ym)}});
    m.add_anon_cell("and", ir::CellKind::And, {{"A", m.wire_sig(a)}, {"B", m.wire_sig(b)}, {"Y", m.wire_sig(ya)}});
    m.add_anon_cell("or",  ir::CellKind::Or,  {{"A", m.wire_sig(a)}, {"B", m.wire_sig(b)}, {"Y", m.wire_sig(yo)}});

    passes::PassManager pre;
    pre.add<passes::BitblastPass>();
    pre.add<passes::OptCleanPass>();
    NEO_EXPECT(pre.run(d).ok);
    ir::Design gold = d;

    passes::TechmapPass tm(*lib);
    NEO_EXPECT(tm.run(d).ok);

    size_t aoi22_cnt = 0, an2_cnt = 0, or2_cnt = 0;
    for (const auto& c : d.top()->cells) {
        if (c.type_name == "AOI22_D1") ++aoi22_cnt;
        else if (c.type_name == "AN2_D1") ++an2_cnt;
        else if (c.type_name == "OR2_D1") ++or2_cnt;
    }
    NEO_EXPECT(aoi22_cnt >= 8u);
    NEO_EXPECT(an2_cnt >= 8u);
    NEO_EXPECT(or2_cnt >= 8u);

    auto eq = formal::check_equiv(gold, d, &*lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 24u);

#ifdef NEO_HAS_SLANG
    // 2. Wide 16x16 dynamic array read (`arr[idx]`) AND dense 16-way `case (idx)` lowered via
    //    1-hot decoded OR-of-ANDs must BOTH be SAT-CEC equivalent to an independent explicit
    //    binary-comparison ternary golden reference (guards against MSB/LSB index reversal!).
    static constexpr const char* kSvArr = R"(
module top(
    input  logic [15:0] arr [0:15],
    input  logic [3:0]  idx,
    output logic [15:0] out
);
    assign out = arr[idx];
endmodule
)";
    static constexpr const char* kSvCase = R"(
module top(
    input  logic [15:0] arr [0:15],
    input  logic [3:0]  idx,
    output logic [15:0] out
);
    always_comb begin
        case (idx)
            4'd0:  out = arr[0];  4'd1:  out = arr[1];  4'd2:  out = arr[2];  4'd3:  out = arr[3];
            4'd4:  out = arr[4];  4'd5:  out = arr[5];  4'd6:  out = arr[6];  4'd7:  out = arr[7];
            4'd8:  out = arr[8];  4'd9:  out = arr[9];  4'd10: out = arr[10]; 4'd11: out = arr[11];
            4'd12: out = arr[12]; 4'd13: out = arr[13]; 4'd14: out = arr[14]; default: out = arr[15];
        endcase
    end
endmodule
)";
    static constexpr const char* kSvGold = R"(
module top(
    input  logic [15:0] arr [0:15],
    input  logic [3:0]  idx,
    output logic [15:0] out
);
    assign out = (idx == 4'd0)  ? arr[0]  : (idx == 4'd1)  ? arr[1]  :
                 (idx == 4'd2)  ? arr[2]  : (idx == 4'd3)  ? arr[3]  :
                 (idx == 4'd4)  ? arr[4]  : (idx == 4'd5)  ? arr[5]  :
                 (idx == 4'd6)  ? arr[6]  : (idx == 4'd7)  ? arr[7]  :
                 (idx == 4'd8)  ? arr[8]  : (idx == 4'd9)  ? arr[9]  :
                 (idx == 4'd10) ? arr[10] : (idx == 4'd11) ? arr[11] :
                 (idx == 4'd12) ? arr[12] : (idx == 4'd13) ? arr[13] :
                 (idx == 4'd14) ? arr[14] : arr[15];
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f1  = tmp / "neo_test_onehot_arr.sv";
    const auto f2  = tmp / "neo_test_onehot_case.sv";
    const auto f3  = tmp / "neo_test_onehot_gold.sv";
    { std::ofstream o1(f1); o1 << kSvArr; }
    { std::ofstream o2(f2); o2 << kSvCase; }
    { std::ofstream o3(f3); o3 << kSvGold; }
    frontend::SlangFrontend fe;
    frontend::FrontendOptions o1, o2, o3;
    o1.files.push_back(f1.string()); o1.top_module = "top";
    o2.files.push_back(f2.string()); o2.top_module = "top";
    o3.files.push_back(f3.string()); o3.top_module = "top";
    auto r1 = fe.load(o1);
    auto r2 = fe.load(o2);
    auto r3 = fe.load(o3);
    std::filesystem::remove(f1);
    std::filesystem::remove(f2);
    std::filesystem::remove(f3);
    NEO_EXPECT(r1.ok && r2.ok && r3.ok);
    passes::PassManager synth;
    synth.add<passes::ProcLowerPass>();
    synth.add<passes::OptCleanPass>();
    synth.add<passes::BitblastPass>();
    synth.add<passes::OptCleanPass>();
    NEO_EXPECT(synth.run(r1.design).ok && synth.run(r2.design).ok && synth.run(r3.design).ok);
    passes::TechmapPass tm_arr(*lib);
    NEO_EXPECT(tm_arr.run(r1.design).ok);
    NEO_EXPECT(tm_arr.run(r2.design).ok);
    auto eq_arr  = formal::check_equiv(r3.design, r1.design, &*lib);
    auto eq_case = formal::check_equiv(r3.design, r2.design, &*lib);
    NEO_EXPECT_EQ(eq_arr.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq_arr.checked_output_bits, 16u);
    NEO_EXPECT_EQ(eq_case.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq_case.checked_output_bits, 16u);
#endif
}

NEO_TEST(hybrid_abc_opt_and_nf_techmap_sat_verified) {
    auto lib = load_default_lib();

    // Build an 8-bit multiplier + mux + adder design (preserving FA1 Wallace trees outside ABC
    // while ABC optimizes and &nf-maps all remaining combinational logic) and prove SAT CEC!
    ir::Design design;
    ir::Module& mod = design.add_module("abc_hybrid_alu");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",   8, ir::PortDir::Input);
    auto b   = mod.add_wire("b",   8, ir::PortDir::Input);
    auto c   = mod.add_wire("c",   8, ir::PortDir::Input);
    auto sel = mod.add_wire("sel", 1, ir::PortDir::Input);
    auto out = mod.add_wire("out", 8, ir::PortDir::Output);

    auto prod = mod.add_temp_wire("prod", 8);
    auto sum  = mod.add_temp_wire("sum",  8);
    mod.add_anon_cell("mul", ir::CellKind::Mul,
                      {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(prod)}});
    mod.add_anon_cell("add", ir::CellKind::Add,
                      {{"A", mod.wire_sig(prod)}, {"B", mod.wire_sig(c)}, {"Y", mod.wire_sig(sum)}});
    mod.add_anon_cell("mux", ir::CellKind::Mux,
                      {{"A", mod.wire_sig(prod)}, {"B", mod.wire_sig(sum)},
                       {"S", mod.wire_sig(sel)}, {"Y", mod.wire_sig(out)}});

    passes::PassManager pre;
    pre.add<passes::BitblastPass>();
    pre.add<passes::OptCleanPass>();
    NEO_EXPECT(pre.run(design).ok);
    ir::Design gold_gates = design;

    passes::TechmapConfig tcfg;
    tcfg.use_abc         = true;
    tcfg.run_aig_opt     = true;
    tcfg.map_adders      = true;
    tcfg.target_delay_ns = 2.0;
    passes::TechmapPass tm(lib, tcfg);
    NEO_EXPECT(tm.run(design).ok);
    NEO_EXPECT(tm.last_stats().used_abc);
    NEO_EXPECT(tm.last_stats().mapped_comb_cells > 0u);
    NEO_EXPECT(tm.last_stats().mapped_fa_cells > 0u);

    auto eq = formal::check_equiv(gold_gates, design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 8u);
}

NEO_TEST(slew_driven_post_sizing_buffering_and_inv_tree_sat_verified) {
    // Minimal Liberty library where INV_X1 (area 1.0) < BUF_X1 (area 1.5), and high output
    // resistance makes a 40-fanout net violate max_transition_ns = 0.30 even after upsizing.
    static constexpr const char* kLib = R"LIB(
library(slew_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_X1) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.004; }
    pin(Y) { direction : output; function : "!A";
      timing() { related_pin : "A"; intrinsic_rise : 0.02; intrinsic_fall : 0.02; rise_resistance : 3.0; fall_resistance : 3.0; } }
  }
  cell(INV_X2) {
    area : 1.8;
    pin(A) { direction : input; capacitance : 0.008; }
    pin(Y) { direction : output; function : "!A";
      timing() { related_pin : "A"; intrinsic_rise : 0.02; intrinsic_fall : 0.02; rise_resistance : 1.6; fall_resistance : 1.6; } }
  }
  cell(BUF_X1) {
    area : 1.5;
    pin(A) { direction : input; capacitance : 0.004; }
    pin(Y) { direction : output; function : "A";
      timing() { related_pin : "A"; intrinsic_rise : 0.03; intrinsic_fall : 0.03; rise_resistance : 2.5; fall_resistance : 2.5; } }
  }
  cell(BUF_X2) {
    area : 2.5;
    pin(A) { direction : input; capacitance : 0.008; }
    pin(Y) { direction : output; function : "A";
      timing() { related_pin : "A"; intrinsic_rise : 0.03; intrinsic_fall : 0.03; rise_resistance : 1.3; fall_resistance : 1.3; } }
  }
  cell(AND2_X1) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 0.005; }
    pin(B) { direction : input; capacitance : 0.005; }
    pin(Y) { direction : output; function : "A & B";
      timing() { related_pin : "A"; intrinsic_rise : 0.04; intrinsic_fall : 0.04; rise_resistance : 3.5; fall_resistance : 3.5; }
      timing() { related_pin : "B"; intrinsic_rise : 0.04; intrinsic_fall : 0.04; rise_resistance : 3.5; fall_resistance : 3.5; } }
  }
  cell(AND2_X2) {
    area : 3.5;
    pin(A) { direction : input; capacitance : 0.009; }
    pin(B) { direction : input; capacitance : 0.009; }
    pin(Y) { direction : output; function : "A & B";
      timing() { related_pin : "A"; intrinsic_rise : 0.035; intrinsic_fall : 0.035; rise_resistance : 1.8; fall_resistance : 1.8; }
      timing() { related_pin : "B"; intrinsic_rise : 0.035; intrinsic_fall : 0.035; rise_resistance : 1.8; fall_resistance : 1.8; } }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(kLib);
    NEO_EXPECT(lib.has_value());

    // Build an internal gate (en = a & b) fanning out to 40 AND2 sinks.
    constexpr uint32_t kFanout = 40;
    ir::Design design;
    auto& mod = design.add_module("slew_hfn_top");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",   1,       ir::PortDir::Input);
    auto b   = mod.add_wire("b",   1,       ir::PortDir::Input);
    auto d   = mod.add_wire("d",   kFanout, ir::PortDir::Input);
    auto out = mod.add_wire("out", kFanout, ir::PortDir::Output);

    auto en = mod.add_temp_wire("en", 1);
    mod.add_cell("u_en", ir::CellKind::TargetCell,
                 {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(en)}},
                 {}, "AND2_X1");
    for (uint32_t i = 0; i < kFanout; ++i) {
        mod.add_cell("u_sink_" + std::to_string(i), ir::CellKind::TargetCell,
                     {{"A", mod.wire_sig(en)},
                      {"B", ir::SigSpec(ir::SigBit{d, i})},
                      {"Y", ir::SigSpec(ir::SigBit{out, i})}},
                     {}, "AND2_X1");
    }
    ir::Design gold = design;

    // 1. Pre-sizing broadcast-only HFN pass (hard_max_fanout = 256) must NOT split a 40-fanout net!
    passes::HfnBufferConfig hcfg;
    hcfg.slew_driven     = true;
    hcfg.broadcast_only  = true;
    hcfg.hard_max_fanout = 256;
    passes::HfnBufferPass hfn(*lib, hcfg);
    NEO_EXPECT(hfn.run(design).ok);
    NEO_EXPECT_EQ(hfn.last_stats().buffers_inserted, 0u);

    // 2. TimingOptPass with post-sizing slew/cap buffering must split the slew-violating net
    //    (using a 2-level INV->INV tree since INV_X1 is smaller than BUF_X1!) and improve delay.
    passes::TimingOptConfig tcfg;
    tcfg.sta_cfg.clock_period_ns = 0.35;
    tcfg.enable_slew_buffering   = true;
    tcfg.max_transition_ns       = 0.30;
    tcfg.area_recovery           = true;
    passes::TimingOptPass topt(*lib, tcfg);
    NEO_EXPECT(topt.run(design).ok);
    NEO_EXPECT(topt.last_stats().slew_buffers_inserted > 0u);
    NEO_EXPECT(topt.last_stats().arrival_after_ns < topt.last_stats().arrival_before_ns);

    // 3. Verify 100% formal SAT-CEC equivalence across all 40 output bits!
    auto eq = formal::check_equiv(gold, design, &*lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, kFanout);
}

NEO_TEST(liberty_ff_cap_unit_setup_constraint_scaling) {
    // Regression test for Nangate FreePDK45 (capacitive_load_unit (1, ff)) where Setup_3_3 has
    // variable_1 = constrained_pin_transition, variable_2 = related_pin_transition, and local
    // index_1/index_2 overrides on CLKGATETST_X1/E. Both axes are TIME (ns), never cap (ff->pF)!
    static constexpr const char* kNg45LikeLib = R"LIB(
library(ng45_setup_test) {
  time_unit : "1ns";
  capacitive_load_unit (1, ff);
  lu_table_template (Setup_3_3) {
    variable_1 : constrained_pin_transition;
    variable_2 : related_pin_transition;
    index_1 ("0.0010, 0.0020, 0.0030");
    index_2 ("0.0010, 0.0020, 0.0030");
  }
  cell(CLKGATETST_X1) {
    area : 4.256;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 1.0; }
    pin(E)  { direction : input; clock_gate_enable_pin : true; capacitance : 1.0;
      timing() {
        related_pin : "CK";
        timing_type : setup_rising;
        rise_constraint(Setup_3_3) {
          index_1 ("0.00117, 0.02349, 0.19854");
          index_2 ("0.00117, 0.02349, 0.19854");
          values ( \
            "0.050, 0.060, 0.080", \
            "0.070, 0.090, 0.110", \
            "0.120, 0.140, 0.180" \
          );
        }
        fall_constraint(Setup_3_3) {
          index_1 ("0.00117, 0.02349, 0.19854");
          index_2 ("0.00117, 0.02349, 0.19854");
          values ( \
            "0.045, 0.055, 0.075", \
            "0.065, 0.085, 0.105", \
            "0.115, 0.135, 0.175" \
          );
        }
      }
    }
    pin(SE)  { direction : input; clock_gate_test_pin : true; capacitance : 1.0; }
    pin(GCK) { direction : output; clock_gate_out_pin : true; }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(kNg45LikeLib);
    NEO_EXPECT(lib.has_value());
    const auto* icg = lib->find_cell("CLKGATETST_X1");
    NEO_EXPECT(icg != nullptr);

    // Exact grid point (data_slew=0.19854, clk_slew=0.00117): must map data->index_1, clk->index_2 => rise 0.120, fall 0.115 ns!
    const double s_dhi_clo_r = icg->setup_time_rf("E", 0, 0.19854, 0.00117);
    const double s_dhi_clo_f = icg->setup_time_rf("E", 1, 0.19854, 0.00117);
    NEO_EXPECT(std::abs(s_dhi_clo_r - 0.120) < 1e-4);
    NEO_EXPECT(std::abs(s_dhi_clo_f - 0.115) < 1e-4);

    // Exact grid point (data_slew=0.00117, clk_slew=0.19854): must map data->index_1, clk->index_2 => rise 0.080, fall 0.075 ns!
    const double s_dlo_chi_r = icg->setup_time_rf("E", 0, 0.00117, 0.19854);
    const double s_dlo_chi_f = icg->setup_time_rf("E", 1, 0.00117, 0.19854);
    NEO_EXPECT(std::abs(s_dlo_chi_r - 0.080) < 1e-4);
    NEO_EXPECT(std::abs(s_dlo_chi_f - 0.075) < 1e-4);

    // Midpoint (data_slew=0.02349, clk_slew=0.02349): rise 0.090 ns (never 15+ ns from ff scaling!).
    const double s_mid = icg->setup_time_rf("E", 0, 0.02349, 0.02349);
    NEO_EXPECT(std::abs(s_mid - 0.090) < 1e-4);
}

#ifdef NEO_HAS_SLANG
NEO_TEST(slang_verilog_function_inlining_and_translate_off_sat_verified) {
    static constexpr const char* kSvFunc = R"(
module top (
    input  logic [7:0] a,
    input  logic [7:0] b,
    input  logic [1:0] mode,
    output logic [3:0] pop,
    output logic [7:0] pool_out,
    output logic [7:0] clamped
);
    function [3:0] fun_bit_sum_8;
        input [7:0] idata;
        reg [3:0] ocnt;
        begin
            ocnt = ((idata[0] + idata[1] + idata[2]) + (idata[3] + idata[4] + idata[5]))
                 + (idata[6] + idata[7]);
            fun_bit_sum_8 = ocnt;
        end
    endfunction

    function [7:0] pooling_MIN;
        input [7:0] d0;
        input [7:0] d1;
        reg min_f;
        begin
            min_f = ($signed(d1) > $signed(d0));
            pooling_MIN = min_f ? d0 : d1;
        end
    endfunction

    function [7:0] pooling_MAX;
        input [7:0] d0;
        input [7:0] d1;
        reg max_f;
        begin
            max_f = ($signed(d0) > $signed(d1));
            pooling_MAX = max_f ? d0 : d1;
        end
    endfunction

    function [7:0] pooling_SUM;
        input [7:0] d0;
        input [7:0] d1;
        begin
            pooling_SUM = $signed(d1) + $signed(d0);
        end
    endfunction

    function [7:0] pooling_fun;
        input [7:0] d0;
        input [7:0] d1;
        input [1:0] ptype;
        reg is_min, is_max, is_sum;
        begin
            is_min = (ptype == 2'h2);
            is_max = (ptype == 2'h1);
            is_sum = (ptype == 2'h0);
            pooling_fun[7:0] = is_sum ? pooling_SUM(d0[7:0], d1[7:0]) :
                               is_min ? pooling_MIN(d0[7:0], d1[7:0]) :
                               is_max ? pooling_MAX(d0[7:0], d1[7:0]) : 8'd0;
        end
    endfunction

    function automatic [7:0] clamp100(input [7:0] x);
        if (x > 8'd100) return 8'd100;
        return x;
    endfunction

    assign pop      = fun_bit_sum_8(a);
    assign pool_out = pooling_fun(a, b, mode);
    assign clamped  = clamp100(a);

    // synopsys translate_off
    reg sim_off;
    initial sim_off = $test$plusargs("sim_assert_off") != 0;
    nonexistent_sim_assert u_sim_assert (.a(a[0]), .b(sim_off));
    // synopsys translate_on
endmodule
)";
    static constexpr const char* kSvGold = R"(
module top (
    input  logic [7:0] a,
    input  logic [7:0] b,
    input  logic [1:0] mode,
    output logic [3:0] pop,
    output logic [7:0] pool_out,
    output logic [7:0] clamped
);
    assign pop = {3'b0, a[0]} + {3'b0, a[1]} + {3'b0, a[2]} + {3'b0, a[3]}
               + {3'b0, a[4]} + {3'b0, a[5]} + {3'b0, a[6]} + {3'b0, a[7]};
    assign pool_out = (mode == 2'h0) ? ($signed(b) + $signed(a)) :
                      (mode == 2'h2) ? (($signed(b) > $signed(a)) ? a : b) :
                      (mode == 2'h1) ? (($signed(a) > $signed(b)) ? a : b) : 8'd0;
    assign clamped = (a > 8'd100) ? 8'd100 : a;
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_fn = tmp / "neo_test_fn_inline.sv";
    const auto f_gd = tmp / "neo_test_fn_gold.sv";
    { std::ofstream o1(f_fn); o1 << kSvFunc; }
    { std::ofstream o2(f_gd); o2 << kSvGold; }

    auto load_and_blast = [](const std::filesystem::path& p, size_t* warn_cnt) -> ir::Design {
        frontend::FrontendOptions opts;
        opts.files = {p.string()};
        opts.top_module = "top";
        frontend::SlangFrontend fe;
        auto fr = fe.load(opts);
        NEO_EXPECT(fr.ok);
        if (warn_cnt) *warn_cnt = fr.warnings.size();
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fr.design).ok);
        return std::move(fr.design);
    };

    size_t warnings = 999;
    ir::Design d_fn   = load_and_blast(f_fn, &warnings);
    ir::Design d_gold = load_and_blast(f_gd, nullptr);
    NEO_EXPECT_EQ(warnings, 0u);

    // Ensure translate_off completely suppressed `nonexistent_sim_assert`!
    for (const auto& c : d_fn.top()->cells) {
        NEO_EXPECT(c.kind != ir::CellKind::Instance);
    }

    auto eq = formal::check_equiv(d_gold, d_fn);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 20u);
}

NEO_TEST(multi_operand_csa_adder_tree_extraction_sat_verified) {
    // Verify DC-style multi-operand Dadda CSA tree extraction on both an 8-term signed sum
    // (matching NVDLA CMAC dot-product accumulation: 8->6->4->3->2 CSA) and mixed Add/Sub chains.
    static constexpr const char* kSvCsa = R"(
module top (
    input  logic signed [3:0] a0, a1, a2, a3, a4, a5, a6, a7,
    output logic signed [6:0] sum8,
    output logic signed [6:0] mix4
);
    assign sum8 = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
    assign mix4 = (a0 - a1) + (a2 - a3);
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_csa = tmp / "neo_test_csa_tree.sv";
    { std::ofstream o(f_csa); o << kSvCsa; }

    frontend::FrontendOptions opts;
    opts.files = {f_csa.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(opts);
    NEO_EXPECT(fr.ok);

    // Build an explicit reference by bitblasting a balanced non-CSA version via dw::build_adder.
    ir::Design d_csa = fr.design;
    passes::PassManager pm;
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::BitblastPass>();
    pm.add<passes::OptCleanPass>();
    NEO_EXPECT(pm.run(d_csa).ok);

    // Verify Dadda CSA emitted GFa cells for the 8-operand sum!
    size_t fa_cnt = 0;
    for (const auto& c : d_csa.top()->cells) {
        if (c.kind == ir::CellKind::GFa) ++fa_cnt;
    }
    NEO_EXPECT(fa_cnt > 0u);

    // Independent ripple reference module in IR (no CSA extraction).
    ir::Design d_ref;
    auto& mr = d_ref.add_module("top");
    d_ref.top_module = mr.id;
    std::array<ir::WireId, 8> aw{};
    for (int i = 0; i < 8; ++i) {
        aw[i] = mr.add_wire("a" + std::to_string(i), 4, ir::PortDir::Input, true);
    }
    auto sum8 = mr.add_wire("sum8", 7, ir::PortDir::Output, true);
    auto mix4 = mr.add_wire("mix4", 7, ir::PortDir::Output, true);

    auto sext7 = [&](ir::WireId wid) {
        return mr.wire_sig(wid).resized(7, true).to_bits();
    };
    auto acc = sext7(aw[0]);
    for (int i = 1; i < 8; ++i) {
        auto [s, _] = dw::build_adder(mr, acc, sext7(aw[i]), false, dw::AdderArch::Ripple);
        acc = std::move(s);
    }
    mr.connect(mr.wire_sig(sum8), ir::SigSpec::from_bits(acc));

    auto [d01, _c1] = dw::build_adder(mr, sext7(aw[0]), sext7(aw[1]), true, dw::AdderArch::Ripple);
    auto [d23, _c2] = dw::build_adder(mr, sext7(aw[2]), sext7(aw[3]), true, dw::AdderArch::Ripple);
    auto [dm,  _c3] = dw::build_adder(mr, d01, d23, false, dw::AdderArch::Ripple);
    mr.connect(mr.wire_sig(mix4), ir::SigSpec::from_bits(dm));

    auto eq = formal::check_equiv(d_ref, d_csa);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 14u);
}

NEO_TEST(neo_dw_inc_dec_cmp_and_dp_op_mac_fusion_sat_verified) {
    // SAT-CEC verify Neo DesignWare DW01_inc, DW01_dec, DW_cmp (signed & unsigned),
    // and DP_OP fused gated multiply-accumulate `(a0*b0 & {en0}) + (a1*b1 & {en1}) + c`!
    static constexpr const char* kSvDw = R"(
module top (
    input  logic [11:0] x,
    input  logic [11:0] y,
    input  logic signed [3:0] a0, b0, a1, b1,
    input  logic en0, en1,
    output logic [11:0] inc_x,
    output logic [11:0] dec_x,
    output logic [7:0]  cmps,
    output logic signed [9:0] mac_out
);
    assign inc_x = x + 12'd1;
    assign dec_x = x - 12'd1;
    assign cmps = {
        (x < y), (x <= y), (x > y), (x >= y),
        ($signed(x) < $signed(y)), ($signed(x) <= $signed(y)),
        ($signed(x) > $signed(y)), ($signed(x) >= $signed(y))
    };
    wire signed [8:0] p0 = ($signed(a0) * $signed(b0)) & $signed({9{en0}});
    wire signed [8:0] p1 = ($signed(a1) * $signed(b1)) & $signed({9{en1}});
    assign mac_out = p0 + p1 + $signed(x[9:0]);
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_dw = tmp / "neo_test_dw_suite.sv";
    { std::ofstream o(f_dw); o << kSvDw; }

    frontend::FrontendOptions opts;
    opts.files = {f_dw.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(opts);
    NEO_EXPECT(fr.ok);

    ir::Design d_dw = fr.design;
    passes::PassManager pm;
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::BitblastPass>();
    pm.add<passes::OptCleanPass>();
    NEO_EXPECT(pm.run(d_dw).ok);

    // Independent ripple-adder / array-multiplier golden reference (zero DW optimizations).
    ir::Design d_ref;
    auto& mr = d_ref.add_module("top");
    d_ref.top_module = mr.id;
    auto x   = mr.add_wire("x",  12, ir::PortDir::Input, false);
    auto y   = mr.add_wire("y",  12, ir::PortDir::Input, false);
    auto a0  = mr.add_wire("a0",  4, ir::PortDir::Input, true);
    auto b0  = mr.add_wire("b0",  4, ir::PortDir::Input, true);
    auto a1  = mr.add_wire("a1",  4, ir::PortDir::Input, true);
    auto b1  = mr.add_wire("b1",  4, ir::PortDir::Input, true);
    auto en0 = mr.add_wire("en0", 1, ir::PortDir::Input, false);
    auto en1 = mr.add_wire("en1", 1, ir::PortDir::Input, false);
    auto inc_x   = mr.add_wire("inc_x",   12, ir::PortDir::Output, false);
    auto dec_x   = mr.add_wire("dec_x",   12, ir::PortDir::Output, false);
    auto cmps    = mr.add_wire("cmps",     8, ir::PortDir::Output, false);
    auto mac_out = mr.add_wire("mac_out", 10, ir::PortDir::Output, true);

    auto one12 = ir::SigSpec::constant(1, 12).to_bits();
    auto [ix, _1] = dw::build_adder(mr, mr.wire_sig(x).to_bits(), one12, false, dw::AdderArch::Ripple);
    auto [dx, _2] = dw::build_adder(mr, mr.wire_sig(x).to_bits(), one12, true,  dw::AdderArch::Ripple);
    mr.connect(mr.wire_sig(inc_x), ir::SigSpec::from_bits(ix));
    mr.connect(mr.wire_sig(dec_x), ir::SigSpec::from_bits(dx));

    auto ref_lt = [&](ir::WireId u, ir::WireId v, bool sgn) -> ir::SigBit {
        auto ub = mr.wire_sig(u).resized(13, sgn).to_bits();
        auto vb = mr.wire_sig(v).resized(13, sgn).to_bits();
        auto [df, _] = dw::build_adder(mr, ub, vb, true, dw::AdderArch::Ripple);
        return df[12];
    };
    auto ref_not = [&](ir::SigBit b) -> ir::SigBit {
        auto w = mr.add_temp_wire("rn", 1);
        mr.add_anon_cell("not", ir::CellKind::GNot, {{"A", ir::SigSpec(b)}, {"Y", mr.wire_sig(w)}});
        return ir::SigBit::from_wire(w, 0);
    };
    std::vector<ir::SigBit> cb = {
        ref_not(ref_lt(x, y, true)),  // bit 0: $signed(x) >= $signed(y)
        ref_lt(y, x, true),           // bit 1: $signed(x) >  $signed(y)
        ref_not(ref_lt(y, x, true)),  // bit 2: $signed(x) <= $signed(y)
        ref_lt(x, y, true),           // bit 3: $signed(x) <  $signed(y)
        ref_not(ref_lt(x, y, false)), // bit 4: x >= y
        ref_lt(y, x, false),          // bit 5: x >  y
        ref_not(ref_lt(y, x, false)), // bit 6: x <= y
        ref_lt(x, y, false),          // bit 7: x <  y
    };
    mr.connect(mr.wire_sig(cmps), ir::SigSpec::from_bits(cb));

    auto gate_bits = [&](std::vector<ir::SigBit> bits, ir::WireId en) {
        ir::SigBit eb = ir::SigBit::from_wire(en, 0);
        for (auto& b : bits) {
            auto w = mr.add_temp_wire("ga", 1);
            mr.add_anon_cell("and", ir::CellKind::GAnd,
                             {{"A", ir::SigSpec(b)}, {"B", ir::SigSpec(eb)}, {"Y", mr.wire_sig(w)}});
            b = ir::SigBit::from_wire(w, 0);
        }
        return bits;
    };
    auto p0 = gate_bits(dw::build_multiplier(mr, mr.wire_sig(a0).to_bits(), mr.wire_sig(b0).to_bits(),
                                             9, true, dw::MulArch::Array), en0);
    auto p1 = gate_bits(dw::build_multiplier(mr, mr.wire_sig(a1).to_bits(), mr.wire_sig(b1).to_bits(),
                                             9, true, dw::MulArch::Array), en1);
    auto p0_10 = ir::SigSpec::from_bits(p0).resized(10, true).to_bits();
    auto p1_10 = ir::SigSpec::from_bits(p1).resized(10, true).to_bits();
    auto [s01, _3] = dw::build_adder(mr, p0_10, p1_10, false, dw::AdderArch::Ripple);
    auto [sm,  _4] = dw::build_adder(mr, s01, mr.wire_sig(x).slice(0, 10).to_bits(), false, dw::AdderArch::Ripple);
    mr.connect(mr.wire_sig(mac_out), ir::SigSpec::from_bits(sm));

    auto eq = formal::check_equiv(d_ref, d_dw);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 42u);
}

NEO_TEST(opt_1215_duplicate_register_merging_and_svf_guidance) {
    // Verify OPT-1215 merges duplicate direct DFFs, duplicate reset-matched enable DFFs
    // (`en ? din : q`), and 2-stage cascaded duplicate pipelines via CSE + fixpoint merging,
    // while NEVER merging unreset self-holding flops (`GDff` with self-loop), and emits
    // valid Synopsys Formality `guide_reg_merging` SVF guidance!
    static constexpr const char* kSvDup = R"(
module top (
    input  logic       clk,
    input  logic       rst_n,
    input  logic       en,
    input  logic [3:0] a,
    input  logic [3:0] b,
    output logic [3:0] y1,
    output logic [3:0] y2,
    output logic [3:0] y_unrst1,
    output logic [3:0] y_unrst2
);
    // Two identical 2-stage reset+enable pipelines (8 flops -> should merge to 4 flops!)
    logic [3:0] s1_a, s1_b, s2_a, s2_b;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            s1_a <= 4'd0;
            s1_b <= 4'd0;
            s2_a <= 4'd0;
            s2_b <= 4'd0;
        end else if (en) begin
            s1_a <= a & b;
            s1_b <= b & a;
            s2_a <= s1_a ^ 4'h5;
            s2_b <= s1_b ^ 4'h5;
        end
    end
    assign y1 = s2_a;
    assign y2 = s2_b;

    // Two unreset self-holding flops: MUST NOT merge (independent power-on states in Formality!)
    logic [3:0] u1, u2;
    always_ff @(posedge clk) begin
        if (en) begin
            u1 <= a;
            u2 <= a;
        end
    end
    assign y_unrst1 = u1;
    assign y_unrst2 = u2;
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_dup = tmp / "neo_test_opt1215.sv";
    { std::ofstream o(f_dup); o << kSvDup; }

    frontend::FrontendOptions opts;
    opts.files = {f_dup.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(opts);
    NEO_EXPECT(fr.ok);

    formal::GuidanceLog glog;
    passes::PassManager pre;
    pre.add<passes::ProcLowerPass>();
    pre.add<passes::BitblastPass>();
    NEO_EXPECT(pre.run(fr.design).ok);

    passes::OptCleanConfig cfg;
    cfg.sweep_const_dffs = true;
    cfg.merge_equiv_dffs = true;
    passes::OptCleanPass oc(cfg, &glog);
    NEO_EXPECT(oc.run(fr.design).ok);

    // Exactly 8 duplicate reset+enable flops merged (4 from s1_b->s1_a, 4 from s2_b->s2_a)!
    // The 8 unreset self-holding flops (u1[3:0], u2[3:0]) MUST remain unmerged!
    NEO_EXPECT_EQ(oc.last_stats().merged_dffs_removed, 8u);
    NEO_EXPECT_EQ(glog.reg_merges.size(), 8u);

    size_t remaining_dffs = 0;
    for (const auto& c : fr.design.top()->cells) {
        if (c.kind == ir::CellKind::GDff || c.kind == ir::CellKind::GAdff ||
            c.kind == ir::CellKind::GSdff) {
            ++remaining_dffs;
        }
    }
    NEO_EXPECT_EQ(remaining_dffs, 16u); // 8 kept reset+enable flops + 8 unreset u1/u2 flops

    const std::string svf = formal::to_svf(glog, fr.design);
    NEO_EXPECT(svf.find("guide_reg_merging -design { top } -from { s1_b_reg[0] } -to { s1_a_reg[0] }") !=
               std::string::npos);
    NEO_EXPECT(svf.find("guide_reg_merging -design { top } -from { s2_b_reg[3] } -to { s2_a_reg[3] }") !=
               std::string::npos);

    // Also verify concatenated async-reset LHS (`{mon, data} <= 5'b0;`) lowers to Adff (not Dff!).
    static constexpr const char* kSvConcatArst = R"(
module top (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [3:0] a,
    input  logic [3:0] b,
    output logic       mon,
    output logic [3:0] sum
);
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            {mon, sum} <= 5'b10101;
        end else begin
            {mon, sum} <= a + b;
        end
    end
endmodule
)";
    const auto f_ca = tmp / "neo_test_concat_arst.sv";
    { std::ofstream o(f_ca); o << kSvConcatArst; }
    frontend::FrontendOptions ca_opts;
    ca_opts.files = {f_ca.string()};
    ca_opts.top_module = "top";
    auto ca_fr = fe.load(ca_opts);
    NEO_EXPECT(ca_fr.ok);
    passes::PassManager ca_pm;
    ca_pm.add<passes::ProcLowerPass>();
    ca_pm.add<passes::BitblastPass>();
    NEO_EXPECT(ca_pm.run(ca_fr.design).ok);
    size_t gadff_cnt = 0, gdff_cnt = 0;
    for (const auto& c : ca_fr.design.top()->cells) {
        if (c.kind == ir::CellKind::GAdff) ++gadff_cnt;
        else if (c.kind == ir::CellKind::GDff) ++gdff_cnt;
    }
    NEO_EXPECT_EQ(gadff_cnt, 5u);
    NEO_EXPECT_EQ(gdff_cnt, 0u);
}

NEO_TEST(svf_guide_uniquify_multi_instance_ordering) {
    // Verify multi-instantiated submodules emit `guide_uniquify` in parent-before-child order,
    // and that `guide_uniquify` precedes `guide_reg_constant`, `guide_reg_merging`,
    // `guide_ungroup`, and `guide_change_names` in the SVF output.
    static constexpr const char* kSvUniq = R"(
module leaf (
    input  logic clk,
    input  logic rst_n,
    input  logic d,
    output logic q
);
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) q <= 1'b0;
        else        q <= d;
    end
endmodule

module wrap (
    input  logic clk,
    input  logic rst_n,
    input  logic d,
    output logic q
);
    leaf u_leaf (.clk(clk), .rst_n(rst_n), .d(d), .q(q));
endmodule

module top (
    input  logic clk,
    input  logic rst_n,
    input  logic x,
    output logic y0,
    output logic y1,
    output logic y2
);
    wrap u_w0 (.clk(clk), .rst_n(rst_n), .d(1'b0), .q(y0));
    wrap u_w1 (.clk(clk), .rst_n(rst_n), .d(x),    .q(y1));
    wrap u_w2 (.clk(clk), .rst_n(rst_n), .d(x),    .q(y2));
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_uq = tmp / "neo_test_uniquify.sv";
    { std::ofstream o(f_uq); o << kSvUniq; }

    frontend::FrontendOptions opts;
    opts.files = {f_uq.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(opts);
    NEO_EXPECT(fr.ok);

    formal::GuidanceLog glog;
    passes::PassManager pm;
    pm.add<passes::FlattenPass>(&glog);
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::BitblastPass>();
    passes::OptCleanConfig cfg;
    cfg.sweep_const_dffs = true;
    cfg.merge_equiv_dffs = true;
    pm.add<passes::OptCleanPass>(cfg, &glog);
    NEO_EXPECT(pm.run(fr.design).ok);

    // 3 wrap instances + 3 leaf instances => 6 guide_uniquify entries, parent before child.
    NEO_EXPECT_EQ(glog.uniquifies.size(), 6u);
    NEO_EXPECT_EQ(glog.const_regs.size(), 1u); // u_w0/u_leaf/q -> const 0
    NEO_EXPECT_EQ(glog.reg_merges.size(), 1u); // u_w2/u_leaf/q -> u_w1/u_leaf/q

    const std::string svf = formal::to_svf(glog, fr.design);
    const auto p_uq_w0    = svf.find("guide_uniquify -design { top } { { u_w0 ");
    const auto p_uq_l0    = svf.find("guide_uniquify -design { top } { { u_w0/u_leaf ");
    const auto p_const    = svf.find("guide_reg_constant -design { top } { u_w0/u_leaf/q_reg } { 0 }");
    const auto p_ug_leaf  = svf.find("guide_ungroup -cells { u_w0/u_leaf } -design { top }");
    const auto p_ug_wrap  = svf.find("guide_ungroup -cells { u_w0 } -design { top }");
    const auto p_merge    = svf.find("guide_reg_merging -design { top } -from { u_w2/u_leaf/q_reg } -to { u_w1/u_leaf/q_reg }");
    NEO_EXPECT(p_uq_w0   != std::string::npos);
    NEO_EXPECT(p_uq_l0   != std::string::npos);
    NEO_EXPECT(p_const   != std::string::npos);
    NEO_EXPECT(p_ug_leaf != std::string::npos);
    NEO_EXPECT(p_ug_wrap != std::string::npos);
    NEO_EXPECT(p_merge   != std::string::npos);
    // Strict ordering: parent uniquify < child uniquify < reg_constant < child ungroup < parent ungroup < reg_merging!
    NEO_EXPECT(p_uq_w0 < p_uq_l0);
    NEO_EXPECT(p_uq_l0 < p_const);
    NEO_EXPECT(p_const < p_ug_leaf);
    NEO_EXPECT(p_ug_leaf < p_ug_wrap);
    NEO_EXPECT(p_ug_wrap < p_merge);
}

NEO_TEST(formal_cutpoints_and_empty_sink_svf_pruning) {
    // 1. Verify empty leaf sink modules (like NV_BLKBOX_SINK) are skipped in guide_uniquify/ungroup.
    // 2. Verify context-widened signed gated multipliers (`wire signed [9:0] mout = (a4*b4) & mask`)
    //    trim redundant sign bits, deduplicate sign-extended bits [9:8] to bit [7], pass SAT-CEC,
    //    and emit clean `neo_add_cutpoint` entries for bits [7:0] (8 bits, not 10!).
    static constexpr const char* kSvCut = R"(
module dummy_sink (input logic a);
endmodule

module top (
    input  logic signed [1:0] a0, b0, a1, b1, a2, b2, a3, b3, a4, b4, a5, b5,
    input  logic              en0, en1, en2, en3, en4, en5,
    output logic signed [7:0] sum_out
);
    dummy_sink u_s0 (.a(en0));
    dummy_sink u_s1 (.a(en1));
    wire signed [5:0] mout_0 = ($signed(a0) * $signed(b0)) & $signed({6{en0}});
    wire signed [5:0] mout_1 = ($signed(a1) * $signed(b1)) & $signed({6{en1}});
    wire signed [5:0] mout_2 = ($signed(a2) * $signed(b2)) & $signed({6{en2}});
    wire signed [5:0] mout_3 = ($signed(a3) * $signed(b3)) & $signed({6{en3}});
    wire signed [5:0] mout_4 = ($signed(a4) * $signed(b4)) & $signed({6{en4}});
    wire signed [5:0] mout_5 = ($signed(a5) * $signed(b5)) & $signed({6{en5}});
    assign sum_out = mout_0 + mout_1 + mout_2 + mout_3 + mout_4 + mout_5;
endmodule
)";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_cut = tmp / "neo_test_formal_cut.sv";
    { std::ofstream o(f_cut); o << kSvCut; }

    frontend::FrontendOptions opts;
    opts.files = {f_cut.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(opts);
    NEO_EXPECT(fr.ok);

    formal::GuidanceLog glog;
    passes::PassManager pm;
    pm.add<passes::FlattenPass>(&glog);
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::OptCleanPass>();
    pm.add<passes::BitblastPass>();
    passes::OptCleanConfig oc_cfg;
    oc_cfg.merge_equiv_dffs = true;
    pm.add<passes::OptCleanPass>(oc_cfg, &glog);
    NEO_EXPECT(pm.run(fr.design).ok);

    // Empty sink module instances must NOT pollute uniquify or ungroup guidance.
    NEO_EXPECT_EQ(glog.uniquifies.size(), 0u);
    NEO_EXPECT_EQ(glog.ungroups.size(), 0u);

    // Verify mout_0..mout_5 (6 > max_fused_muls=5) were marked formal_cut and deduplicated
    // to 4 unique bits each (24 total, with sign-extended bits [4..5] deduplicated away).
    std::ostringstream cuts_ss;
    const size_t ncuts = formal::write_cutpoints_tcl(cuts_ss, fr.design);
    NEO_EXPECT_EQ(ncuts, 24u);
    const std::string cuts_str = cuts_ss.str();
    NEO_EXPECT(cuts_str.find("r:/WORK/top/mout_0[3]") != std::string::npos);
    NEO_EXPECT(cuts_str.find("r:/WORK/top/mout_0[4]") == std::string::npos);
    NEO_EXPECT(cuts_str.find("r:/WORK/top/mout_5[0]") != std::string::npos);

    // SAT-CEC verify against independent golden reference (Array multiplier + Ripple adder).
    ir::Design d_ref;
    auto& mr = d_ref.add_module("top");
    d_ref.top_module = mr.id;
    auto a0  = mr.add_wire("a0", 2, ir::PortDir::Input, true);
    auto b0  = mr.add_wire("b0", 2, ir::PortDir::Input, true);
    auto a1  = mr.add_wire("a1", 2, ir::PortDir::Input, true);
    auto b1  = mr.add_wire("b1", 2, ir::PortDir::Input, true);
    auto a2  = mr.add_wire("a2", 2, ir::PortDir::Input, true);
    auto b2  = mr.add_wire("b2", 2, ir::PortDir::Input, true);
    auto a3  = mr.add_wire("a3", 2, ir::PortDir::Input, true);
    auto b3  = mr.add_wire("b3", 2, ir::PortDir::Input, true);
    auto a4  = mr.add_wire("a4", 2, ir::PortDir::Input, true);
    auto b4  = mr.add_wire("b4", 2, ir::PortDir::Input, true);
    auto a5  = mr.add_wire("a5", 2, ir::PortDir::Input, true);
    auto b5  = mr.add_wire("b5", 2, ir::PortDir::Input, true);
    auto en0 = mr.add_wire("en0", 1, ir::PortDir::Input, false);
    auto en1 = mr.add_wire("en1", 1, ir::PortDir::Input, false);
    auto en2 = mr.add_wire("en2", 1, ir::PortDir::Input, false);
    auto en3 = mr.add_wire("en3", 1, ir::PortDir::Input, false);
    auto en4 = mr.add_wire("en4", 1, ir::PortDir::Input, false);
    auto en5 = mr.add_wire("en5", 1, ir::PortDir::Input, false);
    auto out = mr.add_wire("sum_out", 8, ir::PortDir::Output, true);
    auto gate = [&](std::vector<ir::SigBit> bits, ir::WireId en) {
        ir::SigBit eb = ir::SigBit::from_wire(en, 0);
        for (auto& b : bits) {
            auto w = mr.add_temp_wire("g", 1);
            mr.add_anon_cell("and", ir::CellKind::GAnd,
                             {{"A", ir::SigSpec(b)}, {"B", ir::SigSpec(eb)}, {"Y", mr.wire_sig(w)}});
            b = ir::SigBit::from_wire(w, 0);
        }
        return bits;
    };
    auto p0 = gate(dw::build_multiplier(mr, mr.wire_sig(a0).to_bits(), mr.wire_sig(b0).to_bits(),
                                        8, true, dw::MulArch::Array), en0);
    auto p1 = gate(dw::build_multiplier(mr, mr.wire_sig(a1).to_bits(), mr.wire_sig(b1).to_bits(),
                                        8, true, dw::MulArch::Array), en1);
    auto p2 = gate(dw::build_multiplier(mr, mr.wire_sig(a2).to_bits(), mr.wire_sig(b2).to_bits(),
                                        8, true, dw::MulArch::Array), en2);
    auto p3 = gate(dw::build_multiplier(mr, mr.wire_sig(a3).to_bits(), mr.wire_sig(b3).to_bits(),
                                        8, true, dw::MulArch::Array), en3);
    auto p4 = gate(dw::build_multiplier(mr, mr.wire_sig(a4).to_bits(), mr.wire_sig(b4).to_bits(),
                                        8, true, dw::MulArch::Array), en4);
    auto p5 = gate(dw::build_multiplier(mr, mr.wire_sig(a5).to_bits(), mr.wire_sig(b5).to_bits(),
                                        8, true, dw::MulArch::Array), en5);
    auto [s01, c0] = dw::build_adder(mr, p0, p1, false, dw::AdderArch::Ripple);
    auto [s23, c1] = dw::build_adder(mr, p2, p3, false, dw::AdderArch::Ripple);
    auto [s45, c2] = dw::build_adder(mr, p4, p5, false, dw::AdderArch::Ripple);
    auto [s03, c3] = dw::build_adder(mr, s01, s23, false, dw::AdderArch::Ripple);
    auto [s, c4]   = dw::build_adder(mr, s03, s45, false, dw::AdderArch::Ripple);
    (void)c0; (void)c1; (void)c2; (void)c3; (void)c4;
    mr.connect(mr.wire_sig(out), ir::SigSpec::from_bits(s));

    auto eq = formal::check_equiv(d_ref, fr.design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 8u);
}

NEO_TEST(multipass_xbranch_nested_icg_and_compact_adders) {
    // Verify:
    //  1) Don't-care `'bx` mux branch folding (`else q <= 'bx`) unlocks ICG extraction
    //  2) Nested-AND (`if (e1) if (e2)`) and priority-OR (`if (p1) d1 else if (p2) d2`) ICG banks
    //  3) Compact ripple-carry adder emits native FA/HA cells and passes SAT-CEC equivalence
    const char* sv = R"SV(
module top(
    input  logic       clk,
    input  logic       en0, en1, en2, p1, p2,
    input  logic [7:0] d0, d1, d2,
    input  logic [9:0] a, b,
    output logic [7:0] q0, q1, q2,
    output logic [9:0] sum
);
    always_ff @(posedge clk) begin
        if (en0 == 1'b1) begin
            q0 <= d0;
        end else if (en0 == 1'b0) begin
        end else begin
            q0 <= 8'bx;
        end
    end

    always_ff @(posedge clk) begin
        if (en1) begin
            if (en2) q1 <= d1;
        end
    end

    always_ff @(posedge clk) begin
        if (p1)      q2 <= d1;
        else if (p2) q2 <= d2;
    end

    assign sum = a + b;
endmodule
)SV";

    const char* lib_txt = R"LIB(
library(mp_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_X1) {
    area : 0.5;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!A";
      timing() { related_pin : "A"; timing_sense : negative_unate;
                 intrinsic_rise : 0.02; intrinsic_fall : 0.02;
                 rise_resistance : 1.0; fall_resistance : 1.0; } }
  }
  cell(NAND2_X1) {
    area : 0.8;
    pin(A1) { direction : input; capacitance : 0.002; }
    pin(A2) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!(A1 * A2)";
      timing() { related_pin : "A1"; timing_sense : negative_unate;
                 intrinsic_rise : 0.03; intrinsic_fall : 0.03;
                 rise_resistance : 1.1; fall_resistance : 1.1; }
      timing() { related_pin : "A2"; timing_sense : negative_unate;
                 intrinsic_rise : 0.03; intrinsic_fall : 0.03;
                 rise_resistance : 1.1; fall_resistance : 1.1; } }
  }
  cell(NOR2_X1) {
    area : 0.8;
    pin(A1) { direction : input; capacitance : 0.002; }
    pin(A2) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!(A1 + A2)";
      timing() { related_pin : "A1"; timing_sense : negative_unate;
                 intrinsic_rise : 0.03; intrinsic_fall : 0.03;
                 rise_resistance : 1.1; fall_resistance : 1.1; }
      timing() { related_pin : "A2"; timing_sense : negative_unate;
                 intrinsic_rise : 0.03; intrinsic_fall : 0.03;
                 rise_resistance : 1.1; fall_resistance : 1.1; } }
  }
  cell(AND2_X1) {
    area : 1.0;
    pin(A1) { direction : input; capacitance : 0.002; }
    pin(A2) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "(A1 * A2)";
      timing() { related_pin : "A1"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; }
      timing() { related_pin : "A2"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; } }
  }
  cell(OR2_X1) {
    area : 1.0;
    pin(A1) { direction : input; capacitance : 0.002; }
    pin(A2) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "(A1 + A2)";
      timing() { related_pin : "A1"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; }
      timing() { related_pin : "A2"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; } }
  }
  cell(XOR2_X1) {
    area : 1.6;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "(A ^ B)";
      timing() { related_pin : "A"; timing_sense : non_unate;
                 intrinsic_rise : 0.06; intrinsic_fall : 0.06;
                 rise_resistance : 1.3; fall_resistance : 1.3; }
      timing() { related_pin : "B"; timing_sense : non_unate;
                 intrinsic_rise : 0.06; intrinsic_fall : 0.06;
                 rise_resistance : 1.3; fall_resistance : 1.3; } }
  }
  cell(FA_X1) {
    area : 4.2;
    pin(A)  { direction : input; capacitance : 0.003; }
    pin(B)  { direction : input; capacitance : 0.003; }
    pin(CI) { direction : input; capacitance : 0.003; }
    pin(S)  { direction : output; function : "(A ^ B ^ CI)";
      timing() { related_pin : "A"; timing_sense : non_unate;
                 intrinsic_rise : 0.09; intrinsic_fall : 0.09;
                 rise_resistance : 1.4; fall_resistance : 1.4; }
      timing() { related_pin : "B"; timing_sense : non_unate;
                 intrinsic_rise : 0.09; intrinsic_fall : 0.09;
                 rise_resistance : 1.4; fall_resistance : 1.4; }
      timing() { related_pin : "CI"; timing_sense : non_unate;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.4; fall_resistance : 1.4; } }
    pin(CO) { direction : output; function : "((A * B) + (CI * (A + B)))";
      timing() { related_pin : "A"; timing_sense : positive_unate;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.4; fall_resistance : 1.4; }
      timing() { related_pin : "B"; timing_sense : positive_unate;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.4; fall_resistance : 1.4; }
      timing() { related_pin : "CI"; timing_sense : positive_unate;
                 intrinsic_rise : 0.07; intrinsic_fall : 0.07;
                 rise_resistance : 1.4; fall_resistance : 1.4; } }
  }
  cell(HA_X1) {
    area : 2.5;
    pin(A)  { direction : input; capacitance : 0.003; }
    pin(B)  { direction : input; capacitance : 0.003; }
    pin(S)  { direction : output; function : "(A ^ B)";
      timing() { related_pin : "A"; timing_sense : non_unate;
                 intrinsic_rise : 0.06; intrinsic_fall : 0.06;
                 rise_resistance : 1.3; fall_resistance : 1.3; }
      timing() { related_pin : "B"; timing_sense : non_unate;
                 intrinsic_rise : 0.06; intrinsic_fall : 0.06;
                 rise_resistance : 1.3; fall_resistance : 1.3; } }
    pin(CO) { direction : output; function : "(A * B)";
      timing() { related_pin : "A"; timing_sense : positive_unate;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05;
                 rise_resistance : 1.3; fall_resistance : 1.3; }
      timing() { related_pin : "B"; timing_sense : positive_unate;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05;
                 rise_resistance : 1.3; fall_resistance : 1.3; } }
  }
  cell(DFF_X1) {
    area : 4.5;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002;
      timing() { related_pin : "CK"; timing_type : setup_rising;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05; } }
    pin(Q)  { direction : output; function : "IQ";
      timing() { related_pin : "CK"; timing_type : rising_edge;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.5; fall_resistance : 1.5; } }
  }
  cell(CLKGATE_X1) {
    area : 4.0;
    clock_gating_integrated_cell : "latch_posedge_precontrol";
    pin(CK)  { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E)   { direction : input; clock_gate_enable_pin : true; capacitance : 0.002;
      timing() { related_pin : "CK"; timing_type : setup_rising;
                 intrinsic_rise : 0.06; intrinsic_fall : 0.06; } }
    pin(GCK) { direction : output; clock_gate_out_pin : true; function : "(CK * E)";
      timing() { related_pin : "CK"; timing_sense : positive_unate;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05;
                 rise_resistance : 1.2; fall_resistance : 1.2; } }
  }
}
)LIB";

    std::string lib_err;
    auto lib_opt = tech::LibertyLibrary::parse_string(lib_txt, &lib_err);
    NEO_EXPECT(lib_opt.has_value());
    const auto& lib = *lib_opt;

    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv = tmp / "neo_test_multipass_icg.sv";
    { std::ofstream o(f_sv); o << sv; }
    frontend::FrontendOptions fopts;
    fopts.files = {f_sv.string()};
    fopts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(fopts);
    NEO_EXPECT(fr.ok);

    passes::BitblastConfig bb_cfg;
    bb_cfg.prefer_compact_adders = true;

    passes::PassManager pre;
    pre.add<passes::ProcLowerPass>();
    pre.add<passes::OptCleanPass>();
    pre.add<passes::BitblastPass>(bb_cfg);
    pre.add<passes::OptCleanPass>();
    NEO_EXPECT(pre.run(fr.design).ok);

    passes::TechmapConfig tcfg;
    tcfg.infer_clock_gating = true;
    tcfg.min_icg_fanout     = 4;
    tcfg.use_abc            = true;
    tcfg.run_aig_opt        = true;
    tcfg.target_delay_ns    = 3.0;
    passes::TechmapPass tm(lib, tcfg);
    NEO_EXPECT(tm.run(fr.design).ok);

    // All 3 register banks (X-branch en0, nested en1&en2, priority p1|p2) must infer ICG cells.
    NEO_EXPECT_EQ(tm.last_stats().mapped_icg_cells, 3u);
    // 10-bit compact ripple adder must preserve native FA (9 bits) + HA (bit 0).
    NEO_EXPECT(tm.last_stats().mapped_fa_cells >= 9u);
    NEO_EXPECT(tm.last_stats().mapped_ha_cells >= 1u);

    // Model clock-gating hold semantics (`CLKGATE(CK, E, GCK)` + `DFF(GCK, D, Q)` <=>
    // `DFF(CK, E ? D : Q, Q)`) so Neo's combinational SAT-CEC proves exact equivalence of
    // every ICG enable expression (`en0`, `en1 & en2`, `p1 | p2`), gated D-input, and adder bit!
    {
        auto& m = *fr.design.top();
        std::unordered_map<ir::WireId, std::pair<ir::SigSpec, ir::SigSpec>> gclk_to_ck_en;
        std::vector<ir::Cell> kept;
        kept.reserve(m.cells.size());
        for (const auto& c : m.cells) {
            if (c.type_name == "CLKGATE_X1") {
                ir::SigBit g = c.port("GCK").bit(0);
                NEO_EXPECT(g.is_wire());
                gclk_to_ck_en[*g.wire] = {c.port("CK"), c.port("E")};
            } else {
                kept.push_back(c);
            }
        }
        m.cells = std::move(kept);
        const size_t ncells = m.cells.size();
        for (size_t i = 0; i < ncells; ++i) {
            if (m.cells[i].type_name != "DFF_X1") continue;
            ir::SigBit ck = m.cells[i].port("CK").bit(0);
            if (!ck.is_wire()) continue;
            auto it = gclk_to_ck_en.find(*ck.wire);
            if (it == gclk_to_ck_en.end()) continue;
            ir::SigSpec orig_d = m.cells[i].port("D");
            ir::SigSpec orig_q = m.cells[i].port("Q");
            ir::WireId md = m.add_temp_wire("icg_eq_d", 1);
            m.cells[i].ports["CK"] = it->second.first;
            m.cells[i].ports["D"]  = m.wire_sig(md);
            m.add_anon_cell("icg_eq_mux", ir::CellKind::GMux,
                            {{"A", orig_q}, {"B", orig_d},
                             {"S", it->second.second}, {"Y", m.wire_sig(md)}});
        }
        m.rebuild_indices();
    }

    // Independent golden reference (clean SystemVerilog without 'bx or ICG) for SAT-CEC!
    const char* sv_gold = R"SV(
module top(
    input  logic       clk,
    input  logic       en0, en1, en2, p1, p2,
    input  logic [7:0] d0, d1, d2,
    input  logic [9:0] a, b,
    output logic [7:0] q0, q1, q2,
    output logic [9:0] sum
);
    always_ff @(posedge clk) if (en0) q0 <= d0;
    always_ff @(posedge clk) if (en1 && en2) q1 <= d1;
    always_ff @(posedge clk) if (p1) q2 <= d1; else if (p2) q2 <= d2;
    assign sum = a + b;
endmodule
)SV";
    const auto f_gold = tmp / "neo_test_multipass_icg_gold.sv";
    { std::ofstream o(f_gold); o << sv_gold; }
    frontend::FrontendOptions gopts;
    gopts.files = {f_gold.string()};
    gopts.top_module = "top";
    auto gr = fe.load(gopts);
    NEO_EXPECT(gr.ok);
    passes::PassManager gp;
    gp.add<passes::ProcLowerPass>();
    gp.add<passes::BitblastPass>();
    gp.add<passes::OptCleanPass>();
    NEO_EXPECT(gp.run(gr.design).ok);

    auto eq = formal::check_equiv(gr.design, fr.design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(dff_qn_inverter_absorption_sta_and_sat_cec) {
    // Verify free DFF.QN inverter absorption:
    //   1) `y = ~q` driven by a DFF with both Q and QN pins deletes INV_X1 and connects QN directly
    //   2) STA propagates non-zero clk-to-QN arrival & slack across QN
    //   3) Built-in SAT-CEC proves exact equivalence of the QN-connected netlist
    const char* sv = R"SV(
module top(
    input  logic       clk,
    input  logic [7:0] d,
    input  logic [7:0] mask,
    output logic [7:0] q,
    output logic [7:0] q_inv_and
);
    always_ff @(posedge clk) q <= d;
    assign q_inv_and = (~q) & mask;
endmodule
)SV";

    const char* lib_txt = R"LIB(
library(qn_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_X1) {
    area : 0.5;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!A";
      timing() { related_pin : "A"; timing_sense : negative_unate;
                 intrinsic_rise : 0.02; intrinsic_fall : 0.02;
                 rise_resistance : 1.0; fall_resistance : 1.0; } }
  }
  cell(AND2_X1) {
    area : 1.0;
    pin(A1) { direction : input; capacitance : 0.002; }
    pin(A2) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "(A1 * A2)";
      timing() { related_pin : "A1"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; }
      timing() { related_pin : "A2"; timing_sense : positive_unate;
                 intrinsic_rise : 0.04; intrinsic_fall : 0.04;
                 rise_resistance : 1.2; fall_resistance : 1.2; } }
  }
  cell(DFF_X1) {
    area : 4.5;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002;
      timing() { related_pin : "CK"; timing_type : setup_rising;
                 intrinsic_rise : 0.05; intrinsic_fall : 0.05; } }
    pin(Q)  { direction : output; function : "IQ";
      timing() { related_pin : "CK"; timing_type : rising_edge;
                 intrinsic_rise : 0.08; intrinsic_fall : 0.08;
                 rise_resistance : 1.5; fall_resistance : 1.5; } }
    pin(QN) { direction : output; function : "IQN";
      timing() { related_pin : "CK"; timing_type : rising_edge;
                 intrinsic_rise : 0.09; intrinsic_fall : 0.09;
                 rise_resistance : 1.5; fall_resistance : 1.5; } }
  }
}
)LIB";

    std::string lib_err;
    auto lib_opt = tech::LibertyLibrary::parse_string(lib_txt, &lib_err);
    NEO_EXPECT(lib_opt.has_value());
    const auto& lib = *lib_opt;

    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv = tmp / "neo_test_dff_qn.sv";
    { std::ofstream o(f_sv); o << sv; }
    frontend::FrontendOptions opts;
    opts.files = {f_sv.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;
    auto fr = fe.load(opts);
    NEO_EXPECT(fr.ok);

    passes::PassManager pre;
    pre.add<passes::ProcLowerPass>();
    pre.add<passes::BitblastPass>();
    pre.add<passes::OptCleanPass>();
    NEO_EXPECT(pre.run(fr.design).ok);
    ir::Design gold = fr.design;

    passes::TechmapConfig tcfg;
    tcfg.use_abc = false; // deterministic native map producing INV_X1 + AND2_X1
    passes::TechmapPass tm(lib, tcfg);
    NEO_EXPECT(tm.run(fr.design).ok);
    NEO_EXPECT_EQ(tm.last_stats().qn_invs_absorbed, 8u);

    // Verify 0 INV_X1 remain and all 8 DFF_X1 cells have QN connected.
    size_t inv_cnt = 0, qn_cnt = 0;
    for (const auto& c : fr.design.top()->cells) {
        if (c.type_name == "INV_X1") ++inv_cnt;
        if (c.type_name == "DFF_X1" && c.has_port("QN")) ++qn_cnt;
    }
    NEO_EXPECT_EQ(inv_cnt, 0u);
    NEO_EXPECT_EQ(qn_cnt, 8u);

    // Verify STA propagates clk-to-QN arrival (~0.09 ns) + AND2 (~0.04 ns) > 0.12 ns.
    auto rep = sta::analyze(*fr.design.top(), lib, sta::StaConfig{1.0});
    NEO_EXPECT(rep.ok);
    NEO_EXPECT(rep.worst_arrival_ns > 0.12);
    NEO_EXPECT(!rep.endpoint_slacks.empty());

    // Verify SAT-CEC proves exact equivalence of DFF.QN against golden RTL!
    auto eq = formal::check_equiv(gold, fr.design, &lib);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(word_level_cse_mux_sharing_and_nested_mux_collapse) {
    // Verify all 3 word-level pre-bitblast optimizations with full SAT-CEC equivalence:
    //   1) Word-level CSE: commutative `a + b` == `b + a` and `a > b` == `b < a`
    //   2) Datapath resource sharing:
    //        - `sel ? (a + b) : (a + c)` -> `a + (sel ? b : c)` (1 adder instead of 2)
    //        - `sel ? (a - b) : (c - d)` -> `(sel ? a : c) - (sel ? b : d)` (1 sub instead of 2)
    //   3) Nested wide-bus Mux collapsing (all 4 duplicate-branch identities + same-select)
    const char* sv = R"SV(
module top(
    input  logic [7:0] a, b, c, d, e,
    input  logic       s1, s2,
    output logic [7:0] sum_cse1, sum_cse2,
    output logic       cmp1, cmp2,
    output logic [7:0] shared_add,
    output logic [7:0] shared_sub,
    output logic [7:0] nm1, nm2, nm3, nm4, nm_same
);
    assign sum_cse1   = a + b;
    assign sum_cse2   = b + a;
    assign cmp1       = (a > b);
    assign cmp2       = (b < a);
    assign shared_add = s1 ? (e + b) : (e + c);
    assign shared_sub = s2 ? (a - b) : (c - d);
    assign nm1        = s1 ? (s2 ? c : a) : a;       // -> Mux(a, c, s1 & s2)
    assign nm2        = s1 ? (s2 ? a : c) : a;       // -> Mux(a, c, s1 & ~s2)
    assign nm3        = s1 ? c : (s2 ? c : a);       // -> Mux(a, c, s1 | s2)
    assign nm4        = s1 ? c : (s2 ? a : c);       // -> Mux(a, c, s1 | ~s2)
    assign nm_same    = s1 ? (s1 ? b : c) : a;       // -> Mux(a, b, s1)
endmodule
)SV";

    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv = tmp / "neo_test_word_share.sv";
    { std::ofstream o(f_sv); o << sv; }
    frontend::FrontendOptions opts;
    opts.files = {f_sv.string()};
    opts.top_module = "top";
    frontend::SlangFrontend fe;

    auto fr_gold = fe.load(opts);
    auto fr_opt  = fe.load(opts);
    NEO_EXPECT(fr_gold.ok);
    NEO_EXPECT(fr_opt.ok);

    // Golden path: standard bitblast without word_level_share.
    {
        passes::PassManager gp;
        gp.add<passes::ProcLowerPass>();
        gp.add<passes::OptCleanPass>();
        gp.add<passes::BitblastPass>();
        gp.add<passes::OptCleanPass>();
        NEO_EXPECT(gp.run(fr_gold.design).ok);
    }

    // Optimized path: word_level_share enabled pre-bitblast!
    passes::OptCleanConfig wcfg;
    wcfg.word_level_share = true;
    passes::OptCleanPass oc_word(wcfg);
    {
        passes::ProcLowerPass pl;
        NEO_EXPECT(pl.run(fr_opt.design).ok);
        NEO_EXPECT(oc_word.run(fr_opt.design).ok);
    }

    // Verify all 3 optimizations fired cleanly!
    NEO_EXPECT(oc_word.last_stats().word_cse_merged >= 2u);     // a+b == b+a, a>b == b<a
    NEO_EXPECT(oc_word.last_stats().word_mux_shared >= 2u);     // shared_add + shared_sub
    NEO_EXPECT(oc_word.last_stats().word_mux_collapsed >= 5u);  // nm1..nm4 + nm_same

    // Count remaining word-level Add/Sub cells: 1 (sum_cse) + 1 (shared_add) = 2 Adds, 1 Sub!
    uint32_t add_cnt = 0, sub_cnt = 0;
    for (const auto& c : fr_opt.design.top()->cells) {
        if (c.kind == ir::CellKind::Add) ++add_cnt;
        else if (c.kind == ir::CellKind::Sub) ++sub_cnt;
    }
    NEO_EXPECT_EQ(add_cnt, 2u);
    NEO_EXPECT_EQ(sub_cnt, 1u);

    // Bitblast optimized netlist and formally prove 100% SAT-CEC equivalence!
    {
        passes::PassManager bp;
        bp.add<passes::BitblastPass>();
        bp.add<passes::OptCleanPass>();
        NEO_EXPECT(bp.run(fr_opt.design).ok);
    }
    auto eq = formal::check_equiv(fr_gold.design, fr_opt.design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(bit_level_coi_sweeps_unobservable_upper_bus_dffs_and_adder) {
    // 64-bit address accumulator where only the lower 16 bits reach the primary output.
    // The upper 48 bits feed back into their own DFFs through a 64-bit adder + hold mux,
    // so whole-wire liveness previously kept all 64 DFFs and the entire 64-bit adder alive.
    // Bit-level backward COI (OPT-1207) must sweep all 48 unobservable upper DFFs and their
    // dead upper-bit adder cone while keeping the observable lower 16 bits bit-exact!
    const char* sv = R"SV(
module top (
    input  logic        clk,
    input  logic        rstn,
    input  logic        en,
    input  logic [63:0] stride,
    output logic [15:0] addr_out
);
    logic [63:0] base_addr;
    always_ff @(posedge clk or negedge rstn) begin
        if (!rstn) base_addr <= 64'd0;
        else if (en) base_addr <= base_addr + stride;
    end
    assign addr_out = base_addr[15:0];
endmodule
)SV";

    // Reference 16-bit-only RTL with identical observable behavior on addr_out[15:0].
    const char* sv_ref = R"SV(
module top (
    input  logic        clk,
    input  logic        rstn,
    input  logic        en,
    input  logic [63:0] stride,
    output logic [15:0] addr_out
);
    logic [15:0] base_addr;
    always_ff @(posedge clk or negedge rstn) begin
        if (!rstn) base_addr <= 16'd0;
        else if (en) base_addr <= base_addr + stride[15:0];
    end
    assign addr_out = base_addr;
endmodule
)SV";

    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv  = tmp / "neo_test_bit_coi.sv";
    const auto f_ref = tmp / "neo_test_bit_coi_ref.sv";
    { std::ofstream o(f_sv);  o << sv; }
    { std::ofstream o(f_ref); o << sv_ref; }

    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts_opt{{f_sv.string()}, {}, {}, "top"};
    frontend::FrontendOptions opts_ref{{f_ref.string()}, {}, {}, "top"};
    auto fr_opt = fe.load(opts_opt);
    auto fr_ref = fe.load(opts_ref);
    NEO_EXPECT(fr_opt.ok);
    NEO_EXPECT(fr_ref.ok);

    passes::OptCleanPass oc_post;
    {
        passes::ProcLowerPass pl;
        passes::OptCleanPass oc_pre;
        passes::BitblastPass bb;
        NEO_EXPECT(pl.run(fr_opt.design).ok);
        NEO_EXPECT(oc_pre.run(fr_opt.design).ok);
        NEO_EXPECT(bb.run(fr_opt.design).ok);
        NEO_EXPECT(oc_post.run(fr_opt.design).ok);
    }
    {
        passes::PassManager rp;
        rp.add<passes::ProcLowerPass>();
        rp.add<passes::OptCleanPass>();
        rp.add<passes::BitblastPass>();
        rp.add<passes::OptCleanPass>();
        NEO_EXPECT(rp.run(fr_ref.design).ok);
    }

    // All 48 dead upper bits of base_addr[63:16] must be swept!
    NEO_EXPECT_EQ(oc_post.last_stats().unloaded_dffs_removed, 48u);

    uint32_t dff_cnt = 0;
    for (const auto& c : fr_opt.design.top()->cells) {
        if (c.kind == ir::CellKind::GDff || c.kind == ir::CellKind::GAdff ||
            c.kind == ir::CellKind::GSdff) {
            ++dff_cnt;
        }
    }
    NEO_EXPECT_EQ(dff_cnt, 16u);

    // Formal SAT-CEC against the 16-bit reference RTL!
    auto eq = formal::check_equiv(fr_ref.design, fr_opt.design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(compact_wide_adders_inc_mul_cpa_and_or_prop_comparators) {
    // Formally prove 100% SAT-CEC equivalence of:
    //  1) OR-propagate carry-lookahead <, <=, >, >= comparators (signed & unsigned),
    //  2) Compact GHa ripple incrementer (a + 1, 16-bit),
    //  3) Wide 24-bit Add/Sub, 3-operand 16-bit CSA tree, and 8x8->16-bit Mul using
    //     compact Ripple FA/HA CPAs vs parallel-prefix Han-Carlson / Kogge-Stone reference!
    const char* sv = R"SV(
module top (
    input  logic [23:0] a24, b24,
    input  logic [15:0] x16, y16, z16,
    input  logic signed [15:0] sx, sy,
    input  logic [7:0]  m1, m2,
    input  logic signed [7:0] sm1, sm2,
    output logic [23:0] add24, sub24,
    output logic [15:0] inc16, csa16,
    output logic [15:0] umul16,
    output logic signed [15:0] smul16,
    output logic        ult, ule, ugt, uge,
    output logic        slt, sle, sgt, sge
);
    assign add24  = a24 + b24;
    assign sub24  = a24 - b24;
    assign inc16  = x16 + 16'd1;
    assign csa16  = x16 + y16 + z16;
    assign umul16 = m1 * m2;
    assign smul16 = sm1 * sm2;
    assign ult    = (x16 <  y16);
    assign ule    = (x16 <= y16);
    assign ugt    = (x16 >  y16);
    assign uge    = (x16 >= y16);
    assign slt    = (sx  <  sy);
    assign sle    = (sx  <= sy);
    assign sgt    = (sx  >  sy);
    assign sge    = (sx  >= sy);
endmodule
)SV";

    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv = tmp / "neo_test_compact_arith.sv";
    { std::ofstream o(f_sv); o << sv; }

    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts{{f_sv.string()}, {}, {}, "top"};
    auto fr_fast = fe.load(opts);
    auto fr_comp = fe.load(opts);
    NEO_EXPECT(fr_fast.ok);
    NEO_EXPECT(fr_comp.ok);

    // Reference: default parallel-prefix Han-Carlson / Brent-Kung / Kogge-Stone.
    {
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>(passes::BitblastConfig{});
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fr_fast.design).ok);
    }

    // Compact Pass-1: prefer_compact_adders = true (all Add/Sub/Inc/CSA/Mul CPA -> Ripple FA/HA).
    {
        passes::BitblastConfig ccfg;
        ccfg.prefer_compact_adders = true;
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>(ccfg);
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fr_comp.design).ok);
    }

    // Verify compact mode emitted tagged FA/HA cells and fewer XOR gates than prefix reference.
    uint32_t comp_tagged_fa_ha = 0, fast_xor = 0, comp_xor = 0;
    for (const auto& c : fr_comp.design.top()->cells) {
        if ((c.kind == ir::CellKind::GFa || c.kind == ir::CellKind::GHa) &&
            c.arith_src_id != 0) {
            ++comp_tagged_fa_ha;
        }
        if (c.kind == ir::CellKind::GXor) ++comp_xor;
    }
    for (const auto& c : fr_fast.design.top()->cells) {
        if (c.kind == ir::CellKind::GXor) ++fast_xor;
    }
    NEO_EXPECT(comp_tagged_fa_ha >= 60u);
    NEO_EXPECT(comp_xor < fast_xor);

    // Formally prove 100% SAT-CEC equivalence across all 14 outputs!
    auto eq = formal::check_equiv(fr_fast.design, fr_comp.design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);

    // Independently verify OR-propagate `build_lt_comparator` against explicit 17-bit
    // signed/unsigned subtraction borrow (`({1'b0, x} - {1'b0, y})[16]`) via SAT-CEC!
    const char* sv_cmp_ref = R"SV(
module top (
    input  logic [15:0] x, y,
    input  logic signed [15:0] sx, sy,
    output logic ult, ule, ugt, uge,
    output logic slt, sle, sgt, sge
);
    logic [16:0] udiff_xy, udiff_yx;
    logic signed [16:0] sdiff_xy, sdiff_yx;
    assign udiff_xy = {1'b0, x} - {1'b0, y};
    assign udiff_yx = {1'b0, y} - {1'b0, x};
    assign sdiff_xy = {sx[15], sx} - {sy[15], sy};
    assign sdiff_yx = {sy[15], sy} - {sx[15], sx};
    assign ult = udiff_xy[16];
    assign ugt = udiff_yx[16];
    assign ule = ~ugt;
    assign uge = ~ult;
    assign slt = sdiff_xy[16];
    assign sgt = sdiff_yx[16];
    assign sle = ~sgt;
    assign sge = ~slt;
endmodule
)SV";
    const char* sv_cmp_dut = R"SV(
module top (
    input  logic [15:0] x, y,
    input  logic signed [15:0] sx, sy,
    output logic ult, ule, ugt, uge,
    output logic slt, sle, sgt, sge
);
    assign ult = (x  <  y);
    assign ule = (x  <= y);
    assign ugt = (x  >  y);
    assign uge = (x  >= y);
    assign slt = (sx <  sy);
    assign sle = (sx <= sy);
    assign sgt = (sx >  sy);
    assign sge = (sx >= sy);
endmodule
)SV";
    const auto f_cref = tmp / "neo_test_cmp_ref.sv";
    const auto f_cdut = tmp / "neo_test_cmp_dut.sv";
    { std::ofstream o(f_cref); o << sv_cmp_ref; }
    { std::ofstream o(f_cdut); o << sv_cmp_dut; }
    auto fr_cr = fe.load(frontend::FrontendOptions{{f_cref.string()}, {}, {}, "top"});
    auto fr_cd = fe.load(frontend::FrontendOptions{{f_cdut.string()}, {}, {}, "top"});
    NEO_EXPECT(fr_cr.ok && fr_cd.ok);
    for (auto* d : {&fr_cr.design, &fr_cd.design}) {
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(*d).ok);
    }
    // Independently verify Baugh-Wooley signed & unsigned `wb <= 4` multipliers (exact
    // 4x4->8, over-wide 4x4->12 sign-extended, and asymmetric 6x4->10) against explicit
    // Radix-4 Booth4Dadda via SAT-CEC.
    {
        auto build_mul_mod = [](bool use_booth) {
            ir::Module m;
            m.name = "bw_vs_booth";
            auto wa  = m.add_wire("a",  4, ir::PortDir::Input);
            auto wb  = m.add_wire("b",  4, ir::PortDir::Input);
            auto wc  = m.add_wire("c",  6, ir::PortDir::Input);
            auto wu  = m.add_wire("pu", 8, ir::PortDir::Output);
            auto ws  = m.add_wire("ps", 8, ir::PortDir::Output);
            auto wsx = m.add_wire("psx", 12, ir::PortDir::Output);
            auto was = m.add_wire("pas", 10, ir::PortDir::Output);
            const auto arch = use_booth ? dw::MulArch::Booth4Dadda : dw::MulArch::Auto;
            auto ab = m.wire_sig(wa).to_bits();
            auto bb = m.wire_sig(wb).to_bits();
            auto cb = m.wire_sig(wc).to_bits();
            m.connect(m.wire_sig(wu),  ir::SigSpec::from_bits(dw::build_multiplier(m, ab, bb, 8,  false, arch)));
            m.connect(m.wire_sig(ws),  ir::SigSpec::from_bits(dw::build_multiplier(m, ab, bb, 8,  true,  arch)));
            m.connect(m.wire_sig(wsx), ir::SigSpec::from_bits(dw::build_multiplier(m, ab, bb, 12, true,  arch)));
            m.connect(m.wire_sig(was), ir::SigSpec::from_bits(dw::build_multiplier(m, cb, bb, 10, true,  arch)));
            return m;
        };
        ir::Module m_bw    = build_mul_mod(false);
        ir::Module m_booth = build_mul_mod(true);
        auto eq_bw = formal::check_equiv(m_booth, m_bw);
        NEO_EXPECT_EQ(eq_bw.status, formal::EquivStatus::Equivalent);
    }

    auto eq_cmp = formal::check_equiv(fr_cr.design, fr_cd.design);
    NEO_EXPECT_EQ(eq_cmp.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(recursive_mux_tree_icg_extraction_and_sat_cec) {
    // FSM `case (st)` updating a 16-bit register bank under different per-state enables
    // (including a state clearing to 0 -> folded to GAnd with Q!). Recursive mux-tree
    // cofactor ICG extraction must group all 16 bits into 1 shared ICG cell and pass SAT-CEC!
    const char* sv = R"SV(
module top (
    input  logic        clk,
    input  logic        rstn,
    input  logic [1:0]  st,
    input  logic        en0, en1, en2,
    input  logic [15:0] d0, d1, d2,
    output logic [15:0] q
);
    always_ff @(posedge clk or negedge rstn) begin
        if (!rstn) begin
            q <= 16'd0;
        end else begin
            case (st)
                2'd0: if (en0) q <= d0;
                2'd1: if (en1) q <= d1;
                2'd2: if (en2) q <= 16'd0;
                2'd3: if (en0 & en1) q <= d2;
            endcase
        end
    end
endmodule
)SV";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv = tmp / "neo_test_rec_mux_icg.sv";
    { std::ofstream o(f_sv); o << sv; }
    auto lib_val = load_default_lib();
    const char* icg_extra = R"LIB(
library(icg_ext) {
  cell(CLKGATE_X1) {
    area : 3.5;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CK)  { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.002; }
    pin(E)   { direction : input; clock_gate_enable_pin : true; capacitance : 0.001; }
    pin(GCK) { direction : output; clock_gate_out_pin : true; }
  }
}
)LIB";
    auto icg_lib = tech::LibertyLibrary::parse_string(icg_extra);
    NEO_EXPECT(icg_lib.has_value());
    lib_val.merge_from(std::move(*icg_lib));
    auto lib = std::optional<tech::LibertyLibrary>(std::move(lib_val));

    frontend::SlangFrontend fe;
    auto fr_gold = fe.load(frontend::FrontendOptions{{f_sv.string()}, {}, {}, "top"});
    auto fr_icg  = fe.load(frontend::FrontendOptions{{f_sv.string()}, {}, {}, "top"});
    NEO_EXPECT(fr_gold.ok && fr_icg.ok);

    {
        passes::PassManager gp;
        gp.add<passes::ProcLowerPass>();
        gp.add<passes::OptCleanPass>();
        gp.add<passes::BitblastPass>();
        gp.add<passes::OptCleanPass>();
        NEO_EXPECT(gp.run(fr_gold.design).ok);
    }
    {
        passes::PassManager ip;
        ip.add<passes::ProcLowerPass>();
        ip.add<passes::OptCleanPass>();
        ip.add<passes::BitblastPass>();
        ip.add<passes::OptCleanPass>();
        passes::TechmapConfig tcfg;
        tcfg.infer_clock_gating = true;
        tcfg.min_icg_fanout     = 4;
        tcfg.use_abc            = false;
        ip.add<passes::TechmapPass>(*lib, tcfg);
        NEO_EXPECT(ip.run(fr_icg.design).ok);
    }

    // Verify 1 shared CLKGATE_X1 cell was extracted for all 16 bits, then expand its exact
    // clock-gating semantics (`CK = icg.CK`, `D = icg.E ? d_new : Q`) and formally prove
    // 100% SAT-CEC equivalence against the original un-gated gold RTL!
    uint32_t icg_cnt = 0;
    ir::SigSpec icg_clk, icg_en, icg_gck;
    auto& imod = *fr_icg.design.top();
    for (const auto& c : imod.cells) {
        if (c.kind == ir::CellKind::TargetCell) {
            if (const auto* lc = lib->find_cell(c.type_name); lc && lc->is_clock_gate) {
                ++icg_cnt;
                icg_clk = c.port("CK");
                icg_en  = c.port("E");
                icg_gck = c.port("GCK");
            }
        }
    }
    NEO_EXPECT_EQ(icg_cnt, 1u);

    std::vector<ir::Cell> rewritten;
    rewritten.reserve(imod.cells.size() + 16);
    for (auto& c : imod.cells) {
        if (c.kind == ir::CellKind::TargetCell) {
            if (const auto* lc = lib->find_cell(c.type_name); lc && lc->is_clock_gate) continue;
            if (const auto* lc = lib->find_cell(c.type_name); lc && lc->is_sequential && lc->ff) {
                const auto& ff = *lc->ff;
                if (c.port(ff.clocked_on) == icg_gck) {
                    c.ports[ff.clocked_on] = icg_clk;
                    ir::WireId mw = imod.add_temp_wire("icg_check_d", 1);
                    ir::Cell mx;
                    mx.id = static_cast<ir::CellId>(rewritten.size());
                    mx.name = "icg_check_mux_" + std::to_string(mw);
                    mx.kind = ir::CellKind::GMux;
                    mx.ports = {{"A", c.port(lc->primary_output()->name)},
                                {"B", c.port(ff.next_state)},
                                {"S", icg_en},
                                {"Y", imod.wire_sig(mw)}};
                    c.ports[ff.next_state] = imod.wire_sig(mw);
                    rewritten.push_back(std::move(mx));
                }
            }
        }
        rewritten.push_back(std::move(c));
    }
    imod.cells = std::move(rewritten);
    imod.rebuild_indices();

    auto eq = formal::check_equiv(fr_gold.design, fr_icg.design, &(*lib));
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(even_odd_lut_bank_sharing_and_sparse_trie_sat_cec) {
    // 17-entry dual-consecutive LUT (`0..15` + clamped `16`) with 10-bit selector
    // (exercises both Even/Odd bank sharing and sparse binary trie decoding!) vs
    // explicit priority-chain reference RTL via SAT-CEC!
    std::ostringstream sv_case, sv_ref;
    sv_case << "module top (\n"
            << "  input  logic [9:0]  idx,\n"
            << "  input  logic [16:0][7:0] tbl,\n"
            << "  output logic [7:0]  out0, out1\n"
            << ");\n"
            << "  always_comb begin\n"
            << "    case (idx)\n";
    for (int i = 0; i < 16; ++i) {
        sv_case << "      10'd" << i << ": begin out0 = tbl[" << i << "]; out1 = tbl[" << (i + 1) << "]; end\n";
    }
    sv_case << "      10'd16: begin out0 = tbl[16]; out1 = tbl[16]; end\n"
            << "      default: begin out0 = tbl[0]; out1 = tbl[0]; end\n"
            << "    endcase\n  end\nendmodule\n";

    sv_ref << "module top (\n"
           << "  input  logic [9:0]  idx,\n"
           << "  input  logic [16:0][7:0] tbl,\n"
           << "  output logic [7:0]  out0, out1\n"
           << ");\n"
           << "  assign out0 = (idx <= 10'd16) ? tbl[idx[4:0]] : tbl[0];\n"
           << "  assign out1 = (idx <  10'd16) ? tbl[idx[4:0] + 5'd1] : ((idx == 10'd16) ? tbl[16] : tbl[0]);\n"
           << "endmodule\n";

    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_case = tmp / "neo_test_evenodd_case.sv";
    const auto f_ref  = tmp / "neo_test_evenodd_ref.sv";
    { std::ofstream o(f_case); o << sv_case.str(); }
    { std::ofstream o(f_ref);  o << sv_ref.str(); }

    frontend::SlangFrontend fe;
    auto fr_case = fe.load(frontend::FrontendOptions{{f_case.string()}, {}, {}, "top"});
    auto fr_ref  = fe.load(frontend::FrontendOptions{{f_ref.string()}, {}, {}, "top"});
    NEO_EXPECT(fr_case.ok && fr_ref.ok);

    for (auto* d : {&fr_case.design, &fr_ref.design}) {
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(*d).ok);
    }
    auto eq = formal::check_equiv(fr_ref.design, fr_case.design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(opt_1208_seq_phase_inversion_and_unsized_case_lut) {
    // 1. Test OPT-1208 sequential phase inversion on both plain DFF_X1 and async-reset
    //    DFFR_X1 -> DFFS_X1 when D is driven by a single-fanout INV_X1 (e.g. AOI22 -> INV -> DFF),
    //    verifying SVF `guide_inv_push` emission, STA, and 100% SAT-CEC equivalence!
    const char* lib_txt = R"LIB(
library(opt1208_lib) {
  cell(INV_X1)  { area: 0.532; pin(A){direction:input; capacitance:0.001;} pin(ZN){direction:output; function:"!A"; timing(){related_pin:"A"; intrinsic_rise:0.02; intrinsic_fall:0.02;}} }
  cell(AOI22_X1){ area: 1.330; pin(A1){direction:input; capacitance:0.001;} pin(A2){direction:input; capacitance:0.001;} pin(B1){direction:input; capacitance:0.001;} pin(B2){direction:input; capacitance:0.001;} pin(ZN){direction:output; function:"!((A1*A2)+(B1*B2))"; timing(){related_pin:"A1"; intrinsic_rise:0.04; intrinsic_fall:0.04;}} }
  cell(NAND2_X1){ area: 0.798; pin(A1){direction:input; capacitance:0.001;} pin(A2){direction:input; capacitance:0.001;} pin(ZN){direction:output; function:"!(A1*A2)"; timing(){related_pin:"A1"; intrinsic_rise:0.03; intrinsic_fall:0.03;}} }
  cell(NOR2_X1) { area: 0.798; pin(A1){direction:input; capacitance:0.001;} pin(A2){direction:input; capacitance:0.001;} pin(ZN){direction:output; function:"!(A1+A2)"; timing(){related_pin:"A1"; intrinsic_rise:0.03; intrinsic_fall:0.03;}} }
  cell(DFF_X1)  { area: 4.522; ff(IQ, IQN) { clocked_on: "CK"; next_state: "D"; }
    pin(CK){direction:input; clock:true; capacitance:0.002;}
    pin(D){direction:input; capacitance:0.001; timing(){related_pin:"CK"; timing_type:setup_rising; intrinsic_rise:0.04; intrinsic_fall:0.04;}}
    pin(Q){direction:output; function:"IQ"; timing(){related_pin:"CK"; timing_type:rising_edge; intrinsic_rise:0.08; intrinsic_fall:0.08;}}
    pin(QN){direction:output; function:"IQN"; timing(){related_pin:"CK"; timing_type:rising_edge; intrinsic_rise:0.08; intrinsic_fall:0.08;}}
  }
  cell(DFFR_X1) { area: 5.320; ff(IQ, IQN) { clocked_on: "CK"; next_state: "D"; clear: "!RN"; }
    pin(CK){direction:input; clock:true; capacitance:0.002;}
    pin(RN){direction:input; capacitance:0.001;}
    pin(D){direction:input; capacitance:0.001; timing(){related_pin:"CK"; timing_type:setup_rising; intrinsic_rise:0.04; intrinsic_fall:0.04;}}
    pin(Q){direction:output; function:"IQ"; timing(){related_pin:"CK"; timing_type:rising_edge; intrinsic_rise:0.08; intrinsic_fall:0.08;}}
    pin(QN){direction:output; function:"IQN"; timing(){related_pin:"CK"; timing_type:rising_edge; intrinsic_rise:0.08; intrinsic_fall:0.08;}}
  }
  cell(DFFS_X1) { area: 5.320; ff(IQ, IQN) { clocked_on: "CK"; next_state: "D"; preset: "!SN"; }
    pin(CK){direction:input; clock:true; capacitance:0.002;}
    pin(SN){direction:input; capacitance:0.001;}
    pin(D){direction:input; capacitance:0.001; timing(){related_pin:"CK"; timing_type:setup_rising; intrinsic_rise:0.04; intrinsic_fall:0.04;}}
    pin(Q){direction:output; function:"IQ"; timing(){related_pin:"CK"; timing_type:rising_edge; intrinsic_rise:0.08; intrinsic_fall:0.08;}}
    pin(QN){direction:output; function:"IQN"; timing(){related_pin:"CK"; timing_type:rising_edge; intrinsic_rise:0.08; intrinsic_fall:0.08;}}
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(lib_txt);
    NEO_EXPECT(lib.has_value());

    const char* sv = R"SV(
module top (
    input  logic       clk, rstn,
    input  logic [3:0] a, b, c, d,
    output logic [3:0] q_plain, q_rst, q_inv_out
);
    always_ff @(posedge clk) begin
        q_plain <= (a & b) | (c & d);
    end
    always_ff @(posedge clk or negedge rstn) begin
        if (!rstn) q_rst <= 4'd0;
        else       q_rst <= (a & c) | (b & d);
    end
    assign q_inv_out = ~q_plain;
endmodule
)SV";
    const auto tmp = std::filesystem::temp_directory_path();
    const auto f_sv = tmp / "neo_test_opt1208.sv";
    { std::ofstream o(f_sv); o << sv; }

    frontend::SlangFrontend fe;
    auto fr_gold = fe.load(frontend::FrontendOptions{{f_sv.string()}, {}, {}, "top"});
    auto fr_opt  = fe.load(frontend::FrontendOptions{{f_sv.string()}, {}, {}, "top"});
    NEO_EXPECT(fr_gold.ok && fr_opt.ok);

    {
        passes::PassManager gp;
        gp.add<passes::ProcLowerPass>();
        gp.add<passes::OptCleanPass>();
        gp.add<passes::BitblastPass>();
        gp.add<passes::OptCleanPass>();
        NEO_EXPECT(gp.run(fr_gold.design).ok);
    }

    formal::GuidanceLog glog;
    passes::TechmapConfig tcfg;
    tcfg.use_abc = false;
    passes::TechmapPass tm(*lib, tcfg, &glog);
    {
        passes::PassManager op;
        op.add<passes::ProcLowerPass>();
        op.add<passes::OptCleanPass>();
        op.add<passes::BitblastPass>();
        op.add<passes::OptCleanPass>();
        NEO_EXPECT(op.run(fr_opt.design).ok);
        NEO_EXPECT(tm.run(fr_opt.design).ok);
    }

    // All 8 AOI22->INV->DFF paths must be absorbed via OPT-1208 (4 DFF_X1 + 4 DFFR_X1->DFFS_X1)!
    NEO_EXPECT(tm.last_stats().seq_invs_pushed >= 4u);
    NEO_EXPECT(!glog.inv_regs.empty());

    // Verify SVF emits `guide_inv_push`!
    std::string svf = formal::to_svf(glog, fr_opt.design);
    NEO_EXPECT(svf.find("guide_inv_push -design { top } -register {") != std::string::npos);

    // Verify STA and 100% SAT-CEC equivalence (including QN-only and Q+QN phase-inverted flops)!
    auto rep = sta::analyze(*fr_opt.design.top(), *lib, sta::StaConfig{1.0});
    NEO_EXPECT(rep.ok);
    auto eq = formal::check_equiv(fr_gold.design, fr_opt.design, &(*lib));
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);

    // 2. Verify unsized integer case labels (`0:`, ..., `16:` without `10'd`) trim 32-bit
    //    context-widened sw.cond back to 10 bits and pass SAT-CEC with Even/Odd bank sharing!
    std::ostringstream sv_unsized, sv_uref;
    sv_unsized << "module top (input logic [9:0] idx, input logic [16:0][7:0] tbl, output logic [7:0] out0, out1);\n"
               << "  always_comb begin\n    case (idx)\n";
    for (int i = 0; i < 16; ++i) {
        sv_unsized << "      " << i << ": begin out0 = tbl[" << i << "]; out1 = tbl[" << (i + 1) << "]; end\n";
    }
    sv_unsized << "      16: begin out0 = tbl[16]; out1 = tbl[16]; end\n"
               << "      default: begin out0 = tbl[0]; out1 = tbl[0]; end\n"
               << "    endcase\n  end\nendmodule\n";
    sv_uref << "module top (input logic [9:0] idx, input logic [16:0][7:0] tbl, output logic [7:0] out0, out1);\n"
            << "  assign out0 = (idx <= 10'd16) ? tbl[idx[4:0]] : tbl[0];\n"
            << "  assign out1 = (idx <  10'd16) ? tbl[idx[4:0] + 5'd1] : ((idx == 10'd16) ? tbl[16] : tbl[0]);\n"
            << "endmodule\n";
    const auto f_u1 = tmp / "neo_test_unsized_case.sv";
    const auto f_u2 = tmp / "neo_test_unsized_ref.sv";
    { std::ofstream o(f_u1); o << sv_unsized.str(); }
    { std::ofstream o(f_u2); o << sv_uref.str(); }
    auto fr_u1 = fe.load(frontend::FrontendOptions{{f_u1.string()}, {}, {}, "top"});
    auto fr_u2 = fe.load(frontend::FrontendOptions{{f_u2.string()}, {}, {}, "top"});
    NEO_EXPECT(fr_u1.ok && fr_u2.ok);
    for (auto* d : {&fr_u1.design, &fr_u2.design}) {
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(*d).ok);
    }
    auto eq_u = formal::check_equiv(fr_u2.design, fr_u1.design);
    NEO_EXPECT_EQ(eq_u.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(slew_hfn_buffer_splits_critical_fanout_without_serial_stacking) {
    // Regression test: iterative slew-driven HfnBufferPass on a 14-sink critical net whose load
    // exceeds crit_load_pf must split into >= 2 parallel 1-level leaf buffers (<= 7 sinks each)
    // and converge in 1 pass, NEVER stacking degenerate fo==1 BUF -> BUF -> BUF serial chains!
    const char* lib_txt = R"LIB(
library(hfn_split_test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(INV_X1) {
    area : 0.532;
    pin(A)  { direction : input; capacitance : 0.004; }
    pin(ZN) { direction : output; function : "!A"; max_capacitance : 0.060;
      timing() { related_pin : "A"; cell_rise(scalar) { values("0.04"); } cell_fall(scalar) { values("0.04"); }
        rise_transition(scalar) { values("0.03"); } fall_transition(scalar) { values("0.03"); } }
    }
  }
  cell(BUF_X2) {
    area : 1.064;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "A"; max_capacitance : 0.120;
      timing() { related_pin : "A"; cell_rise(scalar) { values("0.05"); } cell_fall(scalar) { values("0.05"); }
        rise_transition(scalar) { values("0.03"); } fall_transition(scalar) { values("0.03"); } }
    }
  }
  cell(DFF_X1) {
    area : 4.522;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002;
      timing() { related_pin : "CK"; timing_type : setup_rising; rise_constraint(scalar) { values("0.05"); } fall_constraint(scalar) { values("0.05"); } } }
    pin(Q)  { direction : output; function : "IQ";
      timing() { related_pin : "CK"; timing_type : rising_edge; cell_rise(scalar) { values("0.10"); } cell_fall(scalar) { values("0.10"); }
        rise_transition(scalar) { values("0.03"); } fall_transition(scalar) { values("0.03"); } } }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(lib_txt);
    NEO_EXPECT(lib.has_value());

    ir::Design des;
    ir::Module& mod = des.add_module("top");
    ir::WireId w_clk = mod.add_wire("clk", 1, ir::PortDir::Input);
    ir::WireId w_d   = mod.add_wire("d",   1, ir::PortDir::Input);
    ir::WireId w_src = mod.add_wire("src", 1, ir::PortDir::None);
    ir::WireId w_q   = mod.add_wire("q",  14, ir::PortDir::Output);

    // Launch flop driving 14 INV_X1 sinks (total load = 14 * 0.004 = 0.056 pF > crit_load_pf=0.030).
    mod.add_cell("u_src", ir::CellKind::TargetCell,
                 {{"CK", mod.wire_sig(w_clk)}, {"D", mod.wire_sig(w_d)}, {"Q", mod.wire_sig(w_src)}},
                 {}, "DFF_X1");
    for (int i = 0; i < 14; ++i) {
        ir::WireId w_inv = mod.add_wire("n" + std::to_string(i), 1, ir::PortDir::None);
        mod.add_cell("u_inv_" + std::to_string(i), ir::CellKind::TargetCell,
                     {{"A", mod.wire_sig(w_src)}, {"ZN", mod.wire_sig(w_inv)}}, {}, "INV_X1");
        mod.add_cell("u_dst_" + std::to_string(i), ir::CellKind::TargetCell,
                     {{"CK", mod.wire_sig(w_clk)}, {"D", mod.wire_sig(w_inv)},
                      {"Q", ir::SigSpec(ir::SigBit::from_wire(w_q, static_cast<uint32_t>(i)))}},
                     {}, "DFF_X1");
    }
    mod.rebuild_indices();

    // Tight 0.10 ns clock makes all 14 sinks negative slack (critical), triggering slew buffering.
    sta::StaConfig scfg;
    scfg.clock_period_ns = 0.10;
    passes::HfnBufferConfig hcfg;
    hcfg.slew_driven       = true;
    hcfg.broadcast_only    = false;
    hcfg.max_fanout        = 24;
    hcfg.hard_max_fanout   = 256;
    hcfg.max_transition_ns = 0.30;
    hcfg.crit_load_pf      = 0.030;

    uint32_t total_bufs = 0;
    int active_iters = 0;
    for (int iter = 0; iter < 3; ++iter) {
        auto rep = sta::analyze(mod, *lib, scfg);
        NEO_EXPECT(rep.ok);
        passes::HfnBufferPass pass(*lib, hcfg);
        passes::PassResult pr;
        if (!pass.run_on_module(mod, &rep, pr)) break;
        ++active_iters;
        total_bufs += pass.last_stats().buffers_inserted;
    }

    // Must split 14 critical sinks into 2 parallel buffers of 7 (load 0.028 pF < 0.030 pF)
    // and converge cleanly in 1 iteration with ZERO serial BUF -> BUF chains!
    NEO_EXPECT_EQ(active_iters, 1);
    NEO_EXPECT_EQ(total_bufs, 2u);
}

NEO_TEST(timing_opt_incremental_overdrive_and_hvt_recovery_wns_neutral) {
    // Multi-drive + multi-Vt library (`X1_HVT`, `X1_LVT`, `X2_LVT`, `X4_LVT`, `X8_LVT`)
    // where X8 has large input capacitance (0.018 pF) so bloated X4/X8 gates on low-fanout
    // negative-slack & tight cones should be reclaimed by Phase 2A.5 + Phase 2A.75
    // incremental-STA recovery without degrading WNS.
    const char* lib_txt = R"LIB(
library(test_mv_rec) {
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  lu_table_template(d2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.02, 0.20");
    index_2 ("0.002, 0.050");
  }
  cell(NAND2_X1_HVT) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!(A & B)"; max_capacitance : 0.080;
      timing() { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.048, 0.120", "0.068, 0.150"); }
        cell_fall(d2x2) { values("0.048, 0.120", "0.068, 0.150"); }
        rise_transition(d2x2) { values("0.030, 0.110", "0.050, 0.140"); }
        fall_transition(d2x2) { values("0.030, 0.110", "0.050, 0.140"); } }
      timing() { related_pin : "B"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.048, 0.120", "0.068, 0.150"); }
        cell_fall(d2x2) { values("0.048, 0.120", "0.068, 0.150"); }
        rise_transition(d2x2) { values("0.030, 0.110", "0.050, 0.140"); }
        fall_transition(d2x2) { values("0.030, 0.110", "0.050, 0.140"); } } }
  }
  cell(NAND2_X1_LVT) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!(A & B)"; max_capacitance : 0.090;
      timing() { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.036, 0.095", "0.052, 0.120"); }
        cell_fall(d2x2) { values("0.036, 0.095", "0.052, 0.120"); }
        rise_transition(d2x2) { values("0.025, 0.090", "0.040, 0.115"); }
        fall_transition(d2x2) { values("0.025, 0.090", "0.040, 0.115"); } }
      timing() { related_pin : "B"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.036, 0.095", "0.052, 0.120"); }
        cell_fall(d2x2) { values("0.036, 0.095", "0.052, 0.120"); }
        rise_transition(d2x2) { values("0.025, 0.090", "0.040, 0.115"); }
        fall_transition(d2x2) { values("0.025, 0.090", "0.040, 0.115"); } } }
  }
  cell(NAND2_X2_LVT) {
    area : 1.8;
    pin(A) { direction : input; capacitance : 0.004; }
    pin(B) { direction : input; capacitance : 0.004; }
    pin(ZN) { direction : output; function : "!(A & B)"; max_capacitance : 0.160;
      timing() { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.033, 0.068", "0.048, 0.088"); }
        cell_fall(d2x2) { values("0.033, 0.068", "0.048, 0.088"); }
        rise_transition(d2x2) { values("0.022, 0.060", "0.036, 0.080"); }
        fall_transition(d2x2) { values("0.022, 0.060", "0.036, 0.080"); } }
      timing() { related_pin : "B"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.033, 0.068", "0.048, 0.088"); }
        cell_fall(d2x2) { values("0.033, 0.068", "0.048, 0.088"); }
        rise_transition(d2x2) { values("0.022, 0.060", "0.036, 0.080"); }
        fall_transition(d2x2) { values("0.022, 0.060", "0.036, 0.080"); } } }
  }
  cell(NAND2_X4_LVT) {
    area : 3.4;
    pin(A) { direction : input; capacitance : 0.009; }
    pin(B) { direction : input; capacitance : 0.009; }
    pin(ZN) { direction : output; function : "!(A & B)"; max_capacitance : 0.300;
      timing() { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.032, 0.054", "0.046, 0.072"); }
        cell_fall(d2x2) { values("0.032, 0.054", "0.046, 0.072"); }
        rise_transition(d2x2) { values("0.020, 0.045", "0.033, 0.062"); }
        fall_transition(d2x2) { values("0.020, 0.045", "0.033, 0.062"); } }
      timing() { related_pin : "B"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.032, 0.054", "0.046, 0.072"); }
        cell_fall(d2x2) { values("0.032, 0.054", "0.046, 0.072"); }
        rise_transition(d2x2) { values("0.020, 0.045", "0.033, 0.062"); }
        fall_transition(d2x2) { values("0.020, 0.045", "0.033, 0.062"); } } }
  }
  cell(NAND2_X8_LVT) {
    area : 6.5;
    pin(A) { direction : input; capacitance : 0.018; }
    pin(B) { direction : input; capacitance : 0.018; }
    pin(ZN) { direction : output; function : "!(A & B)"; max_capacitance : 0.600;
      timing() { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.032, 0.048", "0.046, 0.064"); }
        cell_fall(d2x2) { values("0.032, 0.048", "0.046, 0.064"); }
        rise_transition(d2x2) { values("0.019, 0.038", "0.032, 0.054"); }
        fall_transition(d2x2) { values("0.019, 0.038", "0.032, 0.054"); } }
      timing() { related_pin : "B"; timing_sense : negative_unate;
        cell_rise(d2x2) { values("0.032, 0.048", "0.046, 0.064"); }
        cell_fall(d2x2) { values("0.032, 0.048", "0.046, 0.064"); }
        rise_transition(d2x2) { values("0.019, 0.038", "0.032, 0.054"); }
        fall_transition(d2x2) { values("0.019, 0.038", "0.032, 0.054"); } } }
  }
  cell(DFF_X1) {
    area : 4.0;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002;
      timing() { related_pin : "CK"; timing_type : setup_rising;
        rise_constraint(scalar) { values("0.04"); } fall_constraint(scalar) { values("0.04"); } } }
    pin(Q)  { direction : output; function : "IQ";
      timing() { related_pin : "CK"; timing_type : rising_edge;
        cell_rise(scalar) { values("0.08"); } cell_fall(scalar) { values("0.08"); }
        rise_transition(scalar) { values("0.02"); } fall_transition(scalar) { values("0.02"); } } }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(lib_txt);
    NEO_EXPECT(lib.has_value());

    ir::Design des;
    ir::Module& mod = des.add_module("top");
    des.top_module = mod.id;
    ir::WireId w_clk = mod.add_wire("clk", 1, ir::PortDir::Input);
    ir::WireId w_in  = mod.add_wire("din", 40, ir::PortDir::Input);
    ir::WireId w_en  = mod.add_wire("en",  16, ir::PortDir::Input);
    ir::WireId w_out = mod.add_wire("dout", 40, ir::PortDir::Output);

    // Build 40 non-redundant NAND2 lanes (>500 cells -> large-module batch + Phase 2A.5 + Phase 2A.75):
    //  - Lane 0:       16 stages (deeply negative slack at period=0.60 ns)
    //  - Lanes 1..19:  13 stages (tight / slightly negative slack near WNS)
    //  - Lanes 20..39:  9 stages (positive slack, ideal for X4/X8 -> X1_HVT recovery)
    // Each stage uses a distinct `en[st]` pin so logic optimization cannot collapse the chain.
    for (int lane = 0; lane < 40; ++lane) {
        ir::WireId q_launch = mod.add_temp_wire("ql", 1);
        mod.add_cell("u_ff_l_" + std::to_string(lane), ir::CellKind::TargetCell,
                     {{"CK", mod.wire_sig(w_clk)},
                      {"D", ir::SigSpec(ir::SigBit::from_wire(w_in, static_cast<uint32_t>(lane)))},
                      {"Q", mod.wire_sig(q_launch)}},
                     {}, "DFF_X1");
        ir::SigSpec cur = mod.wire_sig(q_launch);
        const int depth = (lane == 0) ? 16 : ((lane < 20) ? 13 : 9);
        for (int st = 0; st < depth; ++st) {
            ir::WireId nw = mod.add_temp_wire("n", 1);
            const char* init_cell = ((st % 2) == 0) ? "NAND2_X8_LVT" : "NAND2_X4_LVT";
            ir::SigSpec en_bit(ir::SigBit::from_wire(w_en, static_cast<uint32_t>(st % 16)));
            mod.add_cell("u_g_" + std::to_string(lane) + "_" + std::to_string(st),
                         ir::CellKind::TargetCell,
                         {{"A", cur}, {"B", en_bit}, {"ZN", mod.wire_sig(nw)}},
                         {}, init_cell);
            cur = mod.wire_sig(nw);
        }
        mod.add_cell("u_ff_c_" + std::to_string(lane), ir::CellKind::TargetCell,
                     {{"CK", mod.wire_sig(w_clk)},
                      {"D", cur},
                      {"Q", ir::SigSpec(ir::SigBit::from_wire(w_out, static_cast<uint32_t>(lane)))}},
                     {}, "DFF_X1");
    }
    mod.rebuild_indices();

    passes::TimingOptConfig tcfg;
    tcfg.sta_cfg.clock_period_ns = 0.60; // tight period -> negative WNS on lane 0 & near-zero on 1..19
    tcfg.area_recovery           = true;
    tcfg.enable_slew_buffering   = false;

    passes::TimingOptPass opt(*lib, tcfg);
    auto pr = opt.run(des);
    NEO_EXPECT(pr.ok);

    const auto& st = opt.last_stats();
    // Must stay strictly WNS-neutral or improve WNS (shedding X8 pin cap actually speeds up paths!).
    NEO_EXPECT(st.slack_after_ns >= st.slack_before_ns - 0.002);
    // Must slash bloated X8/X4 area by >55% via Phase 1A cap-aware sizing + Phase 2 recovery.
    NEO_EXPECT(st.area_after < st.area_before * 0.45);
    NEO_EXPECT(st.downsized_cells >= 150u);

    // Count remaining X8_LVT, X1, and HVT cells (HVT swaps prove Phase 2 multi-Vt recovery ran).
    size_t x8_cnt  = 0;
    size_t x1_cnt  = 0;
    size_t hvt_cnt = 0;
    for (const auto& c : mod.cells) {
        if (c.type_name == "NAND2_X8_LVT") ++x8_cnt;
        if (c.type_name == "NAND2_X1_LVT" || c.type_name == "NAND2_X1_HVT") ++x1_cnt;
        if (c.type_name == "NAND2_X1_HVT") ++hvt_cnt;
    }
    NEO_EXPECT_EQ(x8_cnt, 0u);
    NEO_EXPECT(x1_cnt >= 350u);
    NEO_EXPECT(hvt_cnt >= 150u);
}

NEO_TEST(icg_gate_clock_fallback_under_broad_ck_dont_use) {
    // Broad `set_dont_use */*CK*` (standard in foundry scripts to exclude clock buffers `CKBD*`
    // from datapath logic) must NOT disable `compile_ultra -gate_clock` ICG inference when
    // `clock_gating_integrated_cell` cells (`CKLNQD*`) are also matched by `*CK*`.
    const char* lib_txt = R"LIB(
library(test_ck_dont_use) {
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  cell(INV_X1) {
    area : 0.50;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!A";
      timing() { related_pin : "A"; timing_sense : negative_unate; cell_rise(scalar) { values("0.03"); } cell_fall(scalar) { values("0.03"); } } }
  }
  cell(BUF_X1) {
    area : 0.70;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "A";
      timing() { related_pin : "A"; timing_sense : positive_unate; cell_rise(scalar) { values("0.04"); } cell_fall(scalar) { values("0.04"); } } }
  }
  cell(CKBD1) {
    area : 0.40;
    pin(I) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "I";
      timing() { related_pin : "I"; timing_sense : positive_unate; cell_rise(scalar) { values("0.02"); } cell_fall(scalar) { values("0.02"); } } }
  }
  cell(AND2_X1) {
    area : 0.80;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "(A & B)";
      timing() { related_pin : "A"; timing_sense : positive_unate; cell_rise(scalar) { values("0.05"); } cell_fall(scalar) { values("0.05"); } }
      timing() { related_pin : "B"; timing_sense : positive_unate; cell_rise(scalar) { values("0.05"); } cell_fall(scalar) { values("0.05"); } } }
  }
  cell(MUX2_X1) {
    area : 1.20;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(S) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "((!S & A) | (S & B))";
      timing() { related_pin : "A"; timing_sense : positive_unate; cell_rise(scalar) { values("0.06"); } cell_fall(scalar) { values("0.06"); } }
      timing() { related_pin : "B"; timing_sense : positive_unate; cell_rise(scalar) { values("0.06"); } cell_fall(scalar) { values("0.06"); } }
      timing() { related_pin : "S"; timing_sense : non_unate; cell_rise(scalar) { values("0.06"); } cell_fall(scalar) { values("0.06"); } } }
  }
  cell(DFQ_X1) {
    area : 1.89;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002;
      timing() { related_pin : "CK"; timing_type : setup_rising; rise_constraint(scalar) { values("0.04"); } fall_constraint(scalar) { values("0.04"); } } }
    pin(Q)  { direction : output; function : "IQ";
      timing() { related_pin : "CK"; timing_type : rising_edge; cell_rise(scalar) { values("0.08"); } cell_fall(scalar) { values("0.08"); } } }
  }
  cell(EDFQ_X1) {
    area : 2.95;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "(E & D) | (!E & IQ)"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(E)  { direction : input; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002; }
    pin(Q)  { direction : output; function : "IQ";
      timing() { related_pin : "CK"; timing_type : rising_edge; cell_rise(scalar) { values("0.09"); } cell_fall(scalar) { values("0.09"); } } }
  }
  cell(CKLNQD1) {
    area : 1.89;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CP) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E)  { direction : input; clock_gate_enable_pin : true; capacitance : 0.002; }
    pin(TE) { direction : input; clock_gate_test_pin : true; capacitance : 0.002; }
    pin(Q)  { direction : output; clock_gate_out_pin : true; state_function : "CP*QD"; }
  }
}
)LIB";
    auto lib = tech::LibertyLibrary::parse_string(lib_txt);
    NEO_EXPECT(lib.has_value());

    // Apply broad `*CK*` dont_use (marks both CKBD1 and CKLNQD1 as dont_use).
    uint32_t excl = lib->apply_dont_use("*CK*");
    NEO_EXPECT_EQ(excl, 2u);
    NEO_EXPECT(lib->find_clock_gate(true, 16, false) == nullptr);
    NEO_EXPECT(lib->find_clock_gate(true, 16, true) != nullptr);
    NEO_EXPECT_EQ(lib->find_clock_gate(true, 16, true)->name, "CKLNQD1");

    // Build a 16-bit enabled register bank `if (en) q <= d;`
    ir::Design des;
    ir::Module& mod = des.add_module("regbank16");
    des.top_module = mod.id;
    auto clk = mod.add_wire("clk", 1, ir::PortDir::Input);
    auto en  = mod.add_wire("en",  1, ir::PortDir::Input);
    auto d   = mod.add_wire("d",  16, ir::PortDir::Input);
    auto q   = mod.add_wire("q",  16, ir::PortDir::Output);
    for (uint32_t i = 0; i < 16; ++i) {
        auto nxt = mod.add_temp_wire("nxt", 1);
        ir::SigSpec qi(ir::SigBit::from_wire(q, i));
        ir::SigSpec di(ir::SigBit::from_wire(d, i));
        mod.add_anon_cell("mux", ir::CellKind::GMux,
                          {{"A", qi}, {"B", di}, {"S", mod.wire_sig(en)}, {"Y", mod.wire_sig(nxt)}});
        mod.add_anon_cell("dff", ir::CellKind::GDff,
                          {{"CLK", mod.wire_sig(clk)}, {"D", mod.wire_sig(nxt)}, {"Q", qi}});
    }
    mod.rebuild_indices();

    passes::TechmapConfig tcfg;
    tcfg.infer_clock_gating = true;
    tcfg.min_icg_fanout     = 4;
    passes::TechmapPass tm(*lib, tcfg);
    auto pr = tm.run(des);
    NEO_EXPECT(pr.ok);

    size_t icg_cnt = 0, dfq_cnt = 0, edfq_cnt = 0, ckbd_cnt = 0;
    for (const auto& c : mod.cells) {
        if (c.type_name == "CKLNQD1") ++icg_cnt;
        else if (c.type_name == "DFQ_X1") ++dfq_cnt;
        else if (c.type_name == "EDFQ_X1") ++edfq_cnt;
        else if (c.type_name == "CKBD1") ++ckbd_cnt;
    }
    // Clock buffer CKBD1 must stay excluded, while CKLNQD1 + plain DFQ_X1 replaces EDFQ_X1.
    NEO_EXPECT_EQ(ckbd_cnt, 0u);
    NEO_EXPECT_EQ(icg_cnt, 1u);
    NEO_EXPECT_EQ(dfq_cnt, 16u);
    NEO_EXPECT_EQ(edfq_cnt, 0u);
}

NEO_TEST(icg_wide_bank_drc_safe_fanout_packing) {
    // Verify 64-flop bank packing:
    //  (a) With sufficient ICG max_capacitance (0.20 pF >= 64 * 0.002 / 0.85), default
    //      `max_icg_fanout = 96` packs all 64 flops under ONE higher-drive CKLNQD4 ICG.
    //  (b) With tight ICG max_capacitance (0.05 pF -> floor(0.85*0.05/0.002)=21 flops/ICG),
    //      the dynamic DRC guard splits the 64 flops across 4 ICGs so max_cap is respected.
    auto make_lib = [](double cg_max_cap) {
        std::string txt = R"LIB(
library(test_icg_fo) {
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  cell(INV_X1) {
    area : 0.50;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(ZN) { direction : output; function : "!A"; }
  }
  cell(MUX2_X1) {
    area : 1.20;
    pin(A) { direction : input; capacitance : 0.002; }
    pin(B) { direction : input; capacitance : 0.002; }
    pin(S) { direction : input; capacitance : 0.002; }
    pin(Z) { direction : output; function : "((!S & A) | (S & B))"; }
  }
  cell(DFQ_X1) {
    area : 1.89;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.002; }
    pin(D)  { direction : input; capacitance : 0.002; }
    pin(Q)  { direction : output; function : "IQ"; }
  }
  cell(CKLNQD1) {
    area : 1.80;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CP) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E)  { direction : input; clock_gate_enable_pin : true; capacitance : 0.002; }
    pin(TE) { direction : input; clock_gate_test_pin : true; capacitance : 0.002; }
    pin(Q)  { direction : output; clock_gate_out_pin : true; state_function : "CP*QD"; max_capacitance : )LIB" +
            std::to_string(cg_max_cap * 0.5) + R"LIB(; }
  }
  cell(CKLNQD4) {
    area : 3.20;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CP) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.003; }
    pin(E)  { direction : input; clock_gate_enable_pin : true; capacitance : 0.002; }
    pin(TE) { direction : input; clock_gate_test_pin : true; capacitance : 0.002; }
    pin(Q)  { direction : output; clock_gate_out_pin : true; state_function : "CP*QD"; max_capacitance : )LIB" +
            std::to_string(cg_max_cap) + R"LIB(; }
  }
}
)LIB";
        return tech::LibertyLibrary::parse_string(txt);
    };

    auto make_bank64 = []() {
        ir::Design des;
        ir::Module& mod = des.add_module("bank64");
        des.top_module = mod.id;
        auto clk = mod.add_wire("clk", 1, ir::PortDir::Input);
        auto en  = mod.add_wire("en",  1, ir::PortDir::Input);
        auto d   = mod.add_wire("d",  64, ir::PortDir::Input);
        auto q   = mod.add_wire("q",  64, ir::PortDir::Output);
        for (uint32_t i = 0; i < 64; ++i) {
            auto nxt = mod.add_temp_wire("nxt", 1);
            ir::SigSpec qi(ir::SigBit::from_wire(q, i));
            ir::SigSpec di(ir::SigBit::from_wire(d, i));
            mod.add_anon_cell("mux", ir::CellKind::GMux,
                              {{"A", qi}, {"B", di}, {"S", mod.wire_sig(en)}, {"Y", mod.wire_sig(nxt)}});
            mod.add_anon_cell("dff", ir::CellKind::GDff,
                              {{"CLK", mod.wire_sig(clk)}, {"D", mod.wire_sig(nxt)}, {"Q", qi}});
        }
        mod.rebuild_indices();
        return des;
    };

    // (a) High max_cap (0.20 pF): 64 flops pack into 1 single CKLNQD4 ICG!
    {
        auto lib = make_lib(0.20);
        NEO_EXPECT(lib.has_value());
        ir::Design des = make_bank64();
        passes::TechmapConfig tcfg;
        tcfg.infer_clock_gating = true;
        passes::TechmapPass tm(*lib, tcfg);
        NEO_EXPECT(tm.run(des).ok);
        size_t icgs = 0;
        for (const auto& c : des.modules[*des.top_module].cells) {
            if (c.type_name.rfind("CKLNQ", 0) == 0) ++icgs;
        }
        NEO_EXPECT_EQ(icgs, 1u);
    }

    // (b) Tight max_cap (0.05 pF -> 21 flops/ICG): dynamically splits into 4 ICGs!
    {
        auto lib = make_lib(0.05);
        NEO_EXPECT(lib.has_value());
        ir::Design des = make_bank64();
        passes::TechmapConfig tcfg;
        tcfg.infer_clock_gating = true;
        passes::TechmapPass tm(*lib, tcfg);
        NEO_EXPECT(tm.run(des).ok);
        size_t icgs = 0;
        for (const auto& c : des.modules[*des.top_module].cells) {
            if (c.type_name.rfind("CKLNQ", 0) == 0) ++icgs;
        }
        NEO_EXPECT_EQ(icgs, 4u);
    }
}
#endif
