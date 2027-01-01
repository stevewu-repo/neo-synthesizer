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

#include "neo/dw/arith_ip.hpp"
#include "neo/formal/cec.hpp"
#include "neo/formal/guidance.hpp"
#include "neo/formal/sat_solver.hpp"
#include "neo/formal/smt2_writer.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/passes/bitblast.hpp"
#include "neo/passes/opt_clean.hpp"
#include "neo/passes/pass.hpp"
#include "neo/passes/proc_lower.hpp"

#include <filesystem>
#include <fstream>

using namespace neo;

NEO_TEST(sat_solver_basic_sat_and_unsat) {
    // 1. Satisfiable 3-SAT instance: (x1 | x2) & (~x1 | x3) & (~x2 | ~x3) & (x1)
    auto sat = formal::make_cdcl_solver();
    formal::Lit x1 = sat->new_var();
    formal::Lit x2 = sat->new_var();
    formal::Lit x3 = sat->new_var();
    sat->add_clause({x1, x2});
    sat->add_clause({-x1, x3});
    sat->add_clause({-x2, -x3});
    sat->add_clause({x1});

    NEO_EXPECT_EQ(sat->solve(), formal::SatStatus::Sat);
    NEO_EXPECT(sat->model_value(x1) == true);
    NEO_EXPECT(sat->model_value(x3) == true);
    NEO_EXPECT(sat->model_value(x2) == false);

    // 2. Make it UNSAT by adding (x2).
    sat->add_clause({x2});
    NEO_EXPECT_EQ(sat->solve(), formal::SatStatus::Unsat);
}

NEO_TEST(cec_proves_alu_equivalent_before_and_after_opt_clean) {
    ir::Design design;
    ir::Module& mod = design.add_module("alu8");
    design.top_module = mod.id;

    auto a   = mod.add_wire("a",   8, ir::PortDir::Input);
    auto b   = mod.add_wire("b",   8, ir::PortDir::Input);
    auto op  = mod.add_wire("op",  2, ir::PortDir::Input);
    auto y   = mod.add_wire("y",   8, ir::PortDir::Output);
    auto lt  = mod.add_wire("lt",  1, ir::PortDir::Output);

    auto sum  = mod.add_temp_wire("sum", 8);
    auto diff = mod.add_temp_wire("diff", 8);
    auto xval = mod.add_temp_wire("xval", 8);
    auto m0   = mod.add_temp_wire("m0", 8);

    mod.add_anon_cell("add", ir::CellKind::Add, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(sum)}});
    mod.add_anon_cell("sub", ir::CellKind::Sub, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(diff)}});
    mod.add_anon_cell("xor", ir::CellKind::Xor, {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(xval)}});
    mod.add_anon_cell("lt",  ir::CellKind::Lt,  {{"A", mod.wire_sig(a)}, {"B", mod.wire_sig(b)}, {"Y", mod.wire_sig(lt)}});

    mod.add_anon_cell("mux0", ir::CellKind::Mux, {
        {"A", mod.wire_sig(sum)}, {"B", mod.wire_sig(diff)},
        {"S", mod.wire_sig(op).slice(0, 1)}, {"Y", mod.wire_sig(m0)},
    });
    mod.add_anon_cell("mux1", ir::CellKind::Mux, {
        {"A", mod.wire_sig(m0)}, {"B", mod.wire_sig(xval)},
        {"S", mod.wire_sig(op).slice(1, 1)}, {"Y", mod.wire_sig(y)},
    });

    // Save word-level RTL for SMT-LIB2 test too.
    ir::Design word_rtl = design;

    passes::PassManager bitblast_only;
    bitblast_only.add<passes::BitblastPass>();
    NEO_EXPECT(bitblast_only.run(design).ok);

    ir::Design gold_gates = design;

    passes::PassManager opt;
    opt.add<passes::OptCleanPass>();
    NEO_EXPECT(opt.run(design).ok);

    // Formally prove pre-opt gates == post-opt gates via SAT CEC.
    auto eq = formal::check_equiv(gold_gates, design);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq.checked_output_bits, 9u);

    // Emit SMT-LIB2 word-level vs gate-level proof and verify structure.
    std::string smt_err;
    std::string smt = formal::to_smt2_equiv(*word_rtl.top(), *design.top(), &smt_err);
    NEO_EXPECT(smt_err.empty());
    NEO_EXPECT(smt.find("(set-logic QF_BV)") != std::string::npos);
    NEO_EXPECT(smt.find("bvadd") != std::string::npos);
    NEO_EXPECT(smt.find("bvsub") != std::string::npos);
    NEO_EXPECT(smt.find("bvult") != std::string::npos);
    NEO_EXPECT(smt.find("(check-sat)") != std::string::npos);
}

NEO_TEST(cec_detects_single_gate_bug_with_counterexample) {
    // Gold: y = a ^ b; Gate: y = a | b (bug when a=1, b=1)
    ir::Design gold, gate;
    {
        auto& m = gold.add_module("top");
        gold.top_module = m.id;
        auto a = m.add_wire("a", 1, ir::PortDir::Input);
        auto b = m.add_wire("b", 1, ir::PortDir::Input);
        auto y = m.add_wire("y", 1, ir::PortDir::Output);
        m.add_anon_cell("xor", ir::CellKind::GXor,
                        {{"A", m.wire_sig(a)}, {"B", m.wire_sig(b)}, {"Y", m.wire_sig(y)}});
    }
    {
        auto& m = gate.add_module("top");
        gate.top_module = m.id;
        auto a = m.add_wire("a", 1, ir::PortDir::Input);
        auto b = m.add_wire("b", 1, ir::PortDir::Input);
        auto y = m.add_wire("y", 1, ir::PortDir::Output);
        m.add_anon_cell("or", ir::CellKind::GOr,
                        {{"A", m.wire_sig(a)}, {"B", m.wire_sig(b)}, {"Y", m.wire_sig(y)}});
    }

    auto eq = formal::check_equiv(gold, gate);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::NotEquivalent);
    NEO_EXPECT_EQ(eq.counterexample.mismatches.size(), 1u);
    // Unique distinguishing assignment is a=1, b=1 -> gold=0, gate=1
    NEO_EXPECT_EQ(eq.counterexample.inputs.at("a[0]"), true);
    NEO_EXPECT_EQ(eq.counterexample.inputs.at("b[0]"), true);
    NEO_EXPECT_EQ(eq.counterexample.mismatches[0].gold_val, false);
    NEO_EXPECT_EQ(eq.counterexample.mismatches[0].gate_val, true);
}

#ifdef NEO_HAS_SLANG
NEO_TEST(slang_formal_equiv_two_sv_counters_and_bug_detection) {
    auto load_and_lower = [](const std::string& filename) {
        frontend::SlangFrontend fe;
        frontend::FrontendOptions opts;
        opts.files.push_back(std::string(NEO_TEST_FIXTURES_DIR) + "/" + filename);
        auto fres = fe.load(opts);
        NEO_EXPECT(fres.ok);

        passes::PassManager pm;
        pm.set_verify_each(true);
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fres.design).ok);
        return fres.design;
    };

    auto d_if      = load_and_lower("counter.sv");
    auto d_ternary = load_and_lower("counter_ternary.sv");
    auto d_buggy   = load_and_lower("counter_buggy.sv");

    // 1. Prove two differently written SV counters are mathematically equivalent!
    auto eq_ok = formal::check_equiv(d_if, d_ternary);
    NEO_EXPECT_EQ(eq_ok.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq_ok.checked_dff_bits, 4u);

    // 2. Prove the +2 buggy counter is caught with rst=0, en=1 counterexample!
    auto eq_bad = formal::check_equiv(d_if, d_buggy);
    NEO_EXPECT_EQ(eq_bad.status, formal::EquivStatus::NotEquivalent);
    NEO_EXPECT(!eq_bad.counterexample.mismatches.empty());
    NEO_EXPECT_EQ(eq_bad.counterexample.inputs.at("rst[0]"), false);
    NEO_EXPECT_EQ(eq_bad.counterexample.inputs.at("en[0]"), true);
}

NEO_TEST(svf_and_formality_tcl_guidance_generation) {
    ir::Design d;
    auto& top = d.add_module("top_chip");
    d.top_module = top.id;

    formal::GuidanceLog log;
    log.ungroups.push_back({"top_chip", "u_alu", "alu_unit"});
    log.reg_maps.push_back({"u_alu/acc", 0, 8, "u_alu__acc_reg_0_", "u_alu__acc", {}});
    log.reg_maps.push_back({"u_alu/rf", 0, 128, "u_alu__rf_reg_1_0_", "u_alu__rf", {1, 0}});
    log.reg_maps.push_back({"u_alu/genblk2.u_bit/q", 0, 1, "u_alu__genblk2_u_bit__q_reg_0_",
                            "u_alu__genblk2_u_bit__q", {0}});
    log.reg_maps.push_back({"REG", 0, 1, "REG_reg", "REG", {}});
    log.const_regs.push_back({"u_alu/const_flag", 1, 4, true, {}});
    // Chained merge: c -> b -> a (all point to surviving master a).
    log.reg_merges.push_back({"u_alu/b", 0, 1, {}, "u_alu/a", 0, 1, {}});
    log.reg_merges.push_back({"u_alu/c", 0, 1, {}, "u_alu/b", 0, 1, {}});
    // Merge into a master that was later constant-folded => promoted to guide_reg_constant!
    log.reg_merges.push_back({"u_alu/dup_const", 0, 1, {}, "u_alu/const_flag", 1, 4, {}});

    formal::FormalityOptions opts;
    opts.rtl_files = {"chip.sv"};
    opts.top_module = "top_chip";
    opts.impl_verilog_path = "chip_mapped.v";
    opts.svf_path = "chip.svf";

    std::string svf = formal::to_svf(log, d, opts);
    NEO_EXPECT(svf.find("guide\n") != std::string::npos);
    NEO_EXPECT(svf.find("{ ungroup_separator __ }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_ungroup -cells { u_alu } -design { top_chip }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_change_names -design { top_chip } { { cell u_alu__acc_reg[0] u_alu__acc_reg_0_ } }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_change_names -design { top_chip } { { cell u_alu__rf_reg[1][0] u_alu__rf_reg_1_0_ } }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_change_names -design { top_chip } { { cell u_alu__genblk2.u_bit__q_reg[0] u_alu__genblk2_u_bit__q_reg_0_ } }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_reg_constant -design { top_chip } { u_alu/const_flag_reg[1] } { 1 } -replaced { svfTrue }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_reg_constant -design { top_chip } { u_alu/dup_const_reg } { 1 } -replaced { svfTrue }") != std::string::npos);
    NEO_EXPECT(svf.find("guide_reg_merging -design { top_chip } -from { u_alu/dup_const_reg }") == std::string::npos);
    NEO_EXPECT(svf.find("guide_reg_merging -design { top_chip } -from { u_alu/c_reg } -to { u_alu/a_reg }") != std::string::npos);
    NEO_EXPECT(svf.find("setup\n") != std::string::npos);

    std::string fm = formal::to_formality_tcl(log, d, opts);
    NEO_EXPECT(fm.find("set_svf \"chip.svf\"") != std::string::npos);
    NEO_EXPECT(fm.find("set_user_match -type cell -noninverted r:/WORK/top_chip/u_alu/acc_reg[0] i:/WORK/top_chip/u_alu__acc_reg_0_") != std::string::npos);
    NEO_EXPECT(fm.find("set_user_match -type cell -noninverted r:/WORK/top_chip/u_alu/rf_reg[1][0] i:/WORK/top_chip/u_alu__rf_reg_1_0_") != std::string::npos);
    NEO_EXPECT(fm.find("verify") != std::string::npos);
}

NEO_TEST(slang_streaming_concat_bit_reversal_sat_equiv) {
    // Formally prove {<<{a}} matches explicit bit reversal {a[0], a[1], ..., a[7]}.
    auto load_sv = [](const std::string& fname, const std::string& src) {
        auto path = std::filesystem::temp_directory_path() / fname;
        {
            std::ofstream ofs(path);
            ofs << src;
        }
        frontend::SlangFrontend fe;
        frontend::FrontendOptions opts;
        opts.files.push_back(path.string());
        auto fres = fe.load(opts);
        std::filesystem::remove(path);
        NEO_EXPECT(fres.ok);
        passes::PassManager pm;
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fres.design).ok);
        return fres.design;
    };

    auto d_stream = load_sv(
        "neo_stream_test.sv",
        "module m(input logic [7:0] a, output logic [7:0] y, output logic [7:0] y4);\n"
        "  assign y  = {<<{a}};\n"
        "  assign y4 = {<<4{a}};\n"
        "endmodule\n");
    auto d_ref = load_sv(
        "neo_stream_ref.sv",
        "module m(input logic [7:0] a, output logic [7:0] y, output logic [7:0] y4);\n"
        "  assign y  = {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]};\n"
        "  assign y4 = {a[3:0], a[7:4]};\n"
        "endmodule\n");

    auto eq = formal::check_equiv(d_ref, d_stream);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(slang_zero_count_replication_in_concat_sat_equiv) {
    // IEEE 1800 §11.4.12.1: `{a, {0{1'b0}}}` must contribute 0 bits (not shift `a` left by 1!).
    auto load_sv = [](const std::string& fname, const std::string& src) {
        auto path = std::filesystem::temp_directory_path() / fname;
        {
            std::ofstream ofs(path);
            ofs << src;
        }
        frontend::SlangFrontend fe;
        frontend::FrontendOptions opts;
        opts.files.push_back(path.string());
        auto fres = fe.load(opts);
        std::filesystem::remove(path);
        NEO_EXPECT(fres.ok);
        passes::PassManager pm;
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fres.design).ok);
        return fres.design;
    };

    auto d_rep = load_sv(
        "neo_zrep.sv",
        "module m #(parameter N = 8) (input logic [N-1:0] a, output logic [N-1:0] y1, output logic [N-1:0] y2);\n"
        "  assign y1 = {a, {N-8{1'b0}}};\n"
        "  assign y2 = {{N-8{1'b1}}, a};\n"
        "endmodule\n");
    auto d_ref = load_sv(
        "neo_zrep_ref.sv",
        "module m #(parameter N = 8) (input logic [N-1:0] a, output logic [N-1:0] y1, output logic [N-1:0] y2);\n"
        "  assign y1 = a;\n"
        "  assign y2 = a;\n"
        "endmodule\n");

    auto eq = formal::check_equiv(d_ref, d_rep);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(slang_comb_ssa_blocking_forwarding_sat_equiv) {
    // Formally prove combinational SSA blocking-assignment forwarding matches explicit RTL
    // for: (1) loop accumulator (popcnt.sv), (2) loop temp reuse (zbkx.sv), (3) if/else temp.
    auto load_sv = [](const std::string& fname, const std::string& src) {
        auto path = std::filesystem::temp_directory_path() / fname;
        {
            std::ofstream ofs(path);
            ofs << src;
        }
        frontend::SlangFrontend fe;
        frontend::FrontendOptions opts;
        opts.files.push_back(path.string());
        auto fres = fe.load(opts);
        std::filesystem::remove(path);
        NEO_EXPECT(fres.ok);
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fres.design).ok);
        return fres.design;
    };

    auto d_ssa = load_sv(
        "neo_ssa_comb.sv",
        "module m(input logic [7:0] a, input logic [7:0] b, input logic sel,\n"
        "         output logic [3:0] pop, output logic [7:0] xp4, output logic [7:0] cond_out);\n"
        "  logic [3:0] sum;\n"
        "  logic [7:0] lookup, tmp;\n"
        "  always_comb begin\n"
        "    sum = 4'd0;\n"
        "    for (int i = 0; i < 8; i++) sum = a[i] ? (sum + 4'd1) : sum;\n"
        "    for (int i = 0; i < 8; i += 4) begin\n"
        "      lookup = a >> {b[i +: 4], 2'b0};\n"
        "      xp4[i +: 4] = lookup[3:0];\n"
        "    end\n"
        "    tmp = a;\n"
        "    if (sel) tmp = b;\n"
        "    cond_out = tmp ^ 8'h5a;\n"
        "  end\n"
        "  assign pop = sum;\n"
        "endmodule\n");

    auto d_ref = load_sv(
        "neo_ssa_ref.sv",
        "module m(input logic [7:0] a, input logic [7:0] b, input logic sel,\n"
        "         output logic [3:0] pop, output logic [7:0] xp4, output logic [7:0] cond_out);\n"
        "  assign pop = {3'b0,a[0]}+{3'b0,a[1]}+{3'b0,a[2]}+{3'b0,a[3]}+\n"
        "               {3'b0,a[4]}+{3'b0,a[5]}+{3'b0,a[6]}+{3'b0,a[7]};\n"
        "  wire [7:0] l0 = a >> {b[3:0], 2'b0};\n"
        "  wire [7:0] l1 = a >> {b[7:4], 2'b0};\n"
        "  assign xp4 = {l1[3:0], l0[3:0]};\n"
        "  assign cond_out = (sel ? b : a) ^ 8'h5a;\n"
        "endmodule\n");

    auto eq = formal::check_equiv(d_ref, d_ssa);
    if (eq.status != formal::EquivStatus::Equivalent) {
        std::cerr << "MISMATCH:\n" << eq.counterexample.to_string() << "\n";
    }
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
}

NEO_TEST(popcount_balanced_tree_and_undriven_zero_tieoff) {
    // 1. Verify balanced popcount tree handles 16-bit conditional-increment loop + non-zero base
    //    and proves 100% SAT-equivalent while staying compact.
    auto load_sv = [](const std::string& fname, const std::string& src) {
        auto path = std::filesystem::temp_directory_path() / fname;
        {
            std::ofstream ofs(path);
            ofs << src;
        }
        frontend::SlangFrontend fe;
        frontend::FrontendOptions opts;
        opts.files.push_back(path.string());
        auto fres = fe.load(opts);
        std::filesystem::remove(path);
        NEO_EXPECT(fres.ok);
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        NEO_EXPECT(pm.run(fres.design).ok);
        return fres.design;
    };

    auto d_loop = load_sv(
        "neo_pop16.sv",
        "module m(input logic [15:0] x, input logic [4:0] base, output logic [4:0] y0, output logic [4:0] y1);\n"
        "  logic [4:0] s0, s1;\n"
        "  always_comb begin\n"
        "    s0 = 5'd0;\n"
        "    for (int i = 0; i < 16; i++) s0 = x[i] ? (s0 + 5'd1) : s0;\n"
        "    s1 = base;\n"
        "    for (int i = 0; i < 16; i++) if (x[i]) s1 = s1 + 5'd1;\n"
        "  end\n"
        "  assign y0 = s0;\n"
        "  assign y1 = s1;\n"
        "endmodule\n");
    auto d_ref = load_sv(
        "neo_pop16_ref.sv",
        "module m(input logic [15:0] x, input logic [4:0] base, output logic [4:0] y0, output logic [4:0] y1);\n"
        "  wire [4:0] c = {4'b0,x[0]}+{4'b0,x[1]}+{4'b0,x[2]}+{4'b0,x[3]}+\n"
        "                 {4'b0,x[4]}+{4'b0,x[5]}+{4'b0,x[6]}+{4'b0,x[7]}+\n"
        "                 {4'b0,x[8]}+{4'b0,x[9]}+{4'b0,x[10]}+{4'b0,x[11]}+\n"
        "                 {4'b0,x[12]}+{4'b0,x[13]}+{4'b0,x[14]}+{4'b0,x[15]};\n"
        "  assign y0 = c;\n"
        "  assign y1 = base + c;\n"
        "endmodule\n");

    auto eq = formal::check_equiv(d_ref, d_loop);
    NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);

    // 2. Verify opt_clean ties undriven internal wires (e.g. uninitialized ROM) to 0 and
    //    collapses dead mux trees cleanly, without touching primary inputs or blackbox ports.
    auto d_und = load_sv(
        "neo_undriven_rom.sv",
        "module m(input logic [1:0] addr, input logic [7:0] ext, output logic [7:0] y);\n"
        "  logic [7:0] rom [3:0];\n"
        "  assign y = rom[addr] | ext;\n"
        "endmodule\n");
    NEO_EXPECT_EQ(d_und.top()->cells.size(), 0u); // `0 | ext` collapsed completely to direct wire!

    // 3. Verify Shannon binary mux-tree & balanced one-hot OR-tree case lowering are 100%
    //    SAT-equivalent to priority if-else chains for both dense 64-entry LUTs and sparse cases!
    auto d_case_lut = load_sv(
        "neo_case_lut.sv",
        "module m(input logic [5:0] a, input logic [11:0] sp, output logic [3:0] y0, output logic [3:0] y1);\n"
        "  always_comb begin\n"
        "    case (a)\n"
        "      6'd0:  y0 = 4'hA; 6'd1:  y0 = 4'h3; 6'd2:  y0 = 4'hF; 6'd3:  y0 = 4'h1;\n"
        "      6'd4:  y0 = 4'h9; 6'd5:  y0 = 4'hC; 6'd6:  y0 = 4'h0; 6'd7:  y0 = 4'h7;\n"
        "      6'd12: y0 = 4'h5; 6'd19: y0 = 4'hE; 6'd31: y0 = 4'h8; 6'd63: y0 = 4'h2;\n"
        "      default: y0 = 4'h6;\n"
        "    endcase\n"
        "    case (sp)\n"
        "      12'h001: y1 = 4'h1; 12'h010: y1 = 4'h2; 12'h100: y1 = 4'h4;\n"
        "      12'h300: y1 = 4'h8; 12'hF12: y1 = 4'hB;\n"
        "      default: y1 = 4'h5;\n"
        "    endcase\n"
        "  end\n"
        "endmodule\n");
    auto d_case_ref = load_sv(
        "neo_case_ref.sv",
        "module m(input logic [5:0] a, input logic [11:0] sp, output logic [3:0] y0, output logic [3:0] y1);\n"
        "  assign y0 = (a==6'd0)?4'hA : (a==6'd1)?4'h3 : (a==6'd2)?4'hF : (a==6'd3)?4'h1 :\n"
        "              (a==6'd4)?4'h9 : (a==6'd5)?4'hC : (a==6'd6)?4'h0 : (a==6'd7)?4'h7 :\n"
        "              (a==6'd12)?4'h5 : (a==6'd19)?4'hE : (a==6'd31)?4'h8 : (a==6'd63)?4'h2 : 4'h6;\n"
        "  assign y1 = (sp==12'h001)?4'h1 : (sp==12'h010)?4'h2 : (sp==12'h100)?4'h4 :\n"
        "              (sp==12'h300)?4'h8 : (sp==12'hF12)?4'hB : 4'h5;\n"
        "endmodule\n");
    auto eq_case = formal::check_equiv(d_case_ref, d_case_lut);
    NEO_EXPECT_EQ(eq_case.status, formal::EquivStatus::Equivalent);
}
#endif

NEO_TEST(dw_booth4_dadda_multiplier_and_prefix_adders_sat_equiv) {
    // 1. Formally prove Kogge-Stone & Brent-Kung == Ripple across power-of-2 & non-power-of-2 widths!
    for (uint32_t w : {16u, 19u, 23u, 24u}) {
        for (bool sub : {false, true}) {
            for (dw::AdderArch arch : {dw::AdderArch::KoggeStone, dw::AdderArch::BrentKung, dw::AdderArch::HanCarlson}) {
                auto make_adder = [&](dw::AdderArch a) {
                    ir::Design d;
                    auto& m = d.add_module("add_t");
                    d.top_module = m.id;
                    auto wa = m.add_wire("a", w, ir::PortDir::Input);
                    auto wb = m.add_wire("b", w, ir::PortDir::Input);
                    auto wy = m.add_wire("y", w + 1, ir::PortDir::Output);
                    auto [sum, co] = dw::build_adder(m, m.wire_sig(wa).to_bits(),
                                                     m.wire_sig(wb).to_bits(), sub, a);
                    sum.push_back(co);
                    m.connect(m.wire_sig(wy), ir::SigSpec::from_bits(sum));
                    return d;
                };
                auto gold = make_adder(dw::AdderArch::Ripple);
                auto impl = make_adder(arch);
                auto eq = formal::check_equiv(gold, impl);
                NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
            }
        }
    }

    // 2. Formally prove Radix-4 Booth + Dadda 3:2 CSA + Kogge-Stone CPA == Reference Array Multiplier
    //    across unsigned, signed (incl. -2^(W-1)*-2^(W-1)), odd, truncated, asymmetric, and zero-MSB cases!
    struct MulCase { uint32_t wa, wb, wy; bool is_signed; bool zero_msb; };
    const std::vector<MulCase> cases = {
        {5, 5, 10, false, false},
        {6, 6, 12, false, false},
        {7, 7, 14, false, false},
        {6, 6,  6, false, false},
        {5, 7, 12, false, false},
        {5, 5, 10, true,  false},
        {6, 6, 12, true,  false},
        {6, 6,  6, true,  false},
        {7, 7, 14, false, true}, // Wally Aprime={1'b0, src[5:0]} style!
    };
    for (const auto& tc : cases) {
        auto make_mul = [&](dw::MulArch arch, dw::MulStats* st) {
            ir::Design d;
            auto& m = d.add_module("mul_t");
            d.top_module = m.id;
            auto wa = m.add_wire("a", tc.wa, ir::PortDir::Input);
            auto wb = m.add_wire("b", tc.wb, ir::PortDir::Input);
            auto wy = m.add_wire("y", tc.wy, ir::PortDir::Output);
            auto abits = m.wire_sig(wa).to_bits();
            auto bbits = m.wire_sig(wb).to_bits();
            if (tc.zero_msb) {
                abits.back() = ir::SigBit::from_const(ir::Bit::Zero);
                bbits.back() = ir::SigBit::from_const(ir::Bit::Zero);
            }
            auto prod = dw::build_multiplier(m, abits, bbits, tc.wy, tc.is_signed, arch, st);
            m.connect(m.wire_sig(wy), ir::SigSpec::from_bits(prod));
            return d;
        };
        dw::MulStats st;
        auto gold = make_mul(dw::MulArch::Array, nullptr);
        auto impl = make_mul(dw::MulArch::Booth4Dadda, &st);
        NEO_EXPECT(st.booth_rows > 0);
        auto eq = formal::check_equiv(gold, impl);
        NEO_EXPECT_EQ(eq.status, formal::EquivStatus::Equivalent);
    }
}
