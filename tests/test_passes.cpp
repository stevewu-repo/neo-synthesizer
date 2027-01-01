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
#include "neo/formal/cec.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/ir/verifier.hpp"
#include "neo/passes/bitblast.hpp"
#include "neo/passes/opt_clean.hpp"
#include "neo/passes/pass.hpp"
#include "neo/passes/proc_lower.hpp"

#include <filesystem>
#include <fstream>
#include <unordered_map>

using namespace neo;

NEO_TEST(pipeline_counter_proc_to_generic_gates) {
    ir::Design design;
    ir::Module& mod = design.add_module("counter4");
    design.top_module = mod.id;

    auto clk = mod.add_wire("clk", 1, ir::PortDir::Input);
    auto rst = mod.add_wire("rst", 1, ir::PortDir::Input);
    auto en  = mod.add_wire("en",  1, ir::PortDir::Input);
    auto q   = mod.add_wire("q",   4, ir::PortDir::Output);

    auto inc = mod.add_temp_wire("inc", 4);
    mod.add_anon_cell("add", ir::CellKind::Add, {
        {"A", mod.wire_sig(q)},
        {"B", ir::SigSpec::constant(1, 4)},
        {"Y", mod.wire_sig(inc)},
    });

    ir::Process proc;
    proc.name = "$proc_cnt";
    auto sw_rst = std::make_unique<ir::ProcSwitch>();
    sw_rst->cond = mod.wire_sig(rst);

    ir::ProcCase c_rst;
    c_rst.compare.push_back(ir::SigSpec::constant(1, 1));
    c_rst.body.push_back(ir::ProcAssign{mod.wire_sig(q), ir::SigSpec::constant(0, 4)});
    sw_rst->cases.push_back(std::move(c_rst));

    ir::ProcCase c_else;
    auto sw_en = std::make_unique<ir::ProcSwitch>();
    sw_en->cond = mod.wire_sig(en);
    ir::ProcCase c_en;
    c_en.compare.push_back(ir::SigSpec::constant(1, 1));
    c_en.body.push_back(ir::ProcAssign{mod.wire_sig(q), mod.wire_sig(inc)});
    sw_en->cases.push_back(std::move(c_en));
    c_else.body.push_back(std::move(sw_en));
    sw_rst->cases.push_back(std::move(c_else));

    proc.root_body.push_back(std::move(sw_rst));
    ir::ProcSync sync;
    sync.kind   = ir::SyncKind::Posedge;
    sync.signal = mod.wire_sig(clk);
    sync.actions.push_back(ir::ProcAssign{mod.wire_sig(q), mod.wire_sig(q)});
    proc.syncs.push_back(std::move(sync));
    mod.add_process(std::move(proc));

    passes::PassManager pm;
    pm.set_verify_each(true);
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::OptCleanPass>();
    pm.add<passes::BitblastPass>();
    pm.add<passes::OptCleanPass>();

    auto pr = pm.run(design);
    NEO_EXPECT(pr.ok);
    NEO_EXPECT(mod.processes.empty());

    // Every remaining cell must be a generic 1-bit gate, including exactly 4 DFFs.
    size_t dff_count = 0;
    for (const auto& c : mod.cells) {
        NEO_EXPECT(ir::is_generic_gate(c.kind));
        if (c.kind == ir::CellKind::GDff) ++dff_count;
    }
    NEO_EXPECT_EQ(dff_count, 4u);

    std::string netlist = backend::to_verilog(design);
    NEO_EXPECT(netlist.find("module counter4") != std::string::npos);
    NEO_EXPECT(netlist.find("\\$_DFF_P_") != std::string::npos);
}

NEO_TEST(opt_clean_eliminates_dead_logic_and_folds_const_mux) {
    ir::Design design;
    ir::Module& mod = design.add_module("fold_test");
    design.top_module = mod.id;

    auto a    = mod.add_wire("a", 4, ir::PortDir::Input);
    auto b    = mod.add_wire("b", 4, ir::PortDir::Input);
    auto y    = mod.add_wire("y", 4, ir::PortDir::Output);
    auto dead = mod.add_wire("dead", 4);

    // Constant-selected mux should fold away completely to `b`.
    mod.add_anon_cell("mux", ir::CellKind::Mux, {
        {"A", mod.wire_sig(a)},
        {"B", mod.wire_sig(b)},
        {"S", ir::SigSpec::constant(1, 1)},
        {"Y", mod.wire_sig(y)},
    });
    // Dead adder whose output is never read should be removed.
    mod.add_anon_cell("dead_add", ir::CellKind::Add, {
        {"A", mod.wire_sig(a)},
        {"B", mod.wire_sig(b)},
        {"Y", mod.wire_sig(dead)},
    });

    passes::PassManager pm;
    pm.add<passes::OptCleanPass>();
    auto pr = pm.run(design);
    NEO_EXPECT(pr.ok);
    NEO_EXPECT_EQ(mod.cells.size(), 0u);
}

#ifdef NEO_HAS_SLANG
NEO_TEST(slang_end_to_end_counter_sv) {
    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts;
    opts.files.push_back(std::string(NEO_TEST_FIXTURES_DIR) + "/counter.sv");

    auto fres = fe.load(opts);
    NEO_EXPECT(fres.ok);
    NEO_EXPECT(fres.design.top() != nullptr);

    passes::PassManager pm;
    pm.set_verify_each(true);
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::OptCleanPass>();
    pm.add<passes::BitblastPass>();
    pm.add<passes::OptCleanPass>();

    auto pr = pm.run(fres.design);
    NEO_EXPECT(pr.ok);

    size_t dff_count = 0;
    for (const auto& c : fres.design.top()->cells) {
        NEO_EXPECT(ir::is_generic_gate(c.kind));
        if (c.kind == ir::CellKind::GDff) ++dff_count;
    }
    NEO_EXPECT_EQ(dff_count, 4u);
}

NEO_TEST(slang_nested_element_select_and_for_loop_async_reset) {
    const auto sv_path =
        std::filesystem::temp_directory_path() / "neo_test_nested_mem_arst.sv";
    {
        std::ofstream ofs(sv_path);
        ofs << R"SV(
        module nested_mem (
            input  logic       clk,
            input  logic       rst_n,
            input  logic       we,
            input  logic [1:0] idx,
            input  logic       way,
            input  logic [3:0] din,
            output logic [3:0] dout
        );
            logic [3:0] mem [0:3][0:1];
            always_ff @(posedge clk or negedge rst_n) begin
                if (!rst_n) begin
                    for (int s = 0; s < 4; s++) begin
                        for (int w = 0; w < 2; w++) mem[s][w] <= 4'd0;
                    end
                end else if (we) begin
                    mem[idx][way] <= din;
                end
            end
            assign dout = mem[idx][way];
        endmodule
    )SV";
    }

    frontend::SlangFrontend fe;
    frontend::FrontendOptions opts;
    opts.files.push_back(sv_path.string());

    auto fres = fe.load(opts);
    std::error_code ec;
    std::filesystem::remove(sv_path, ec);
    NEO_EXPECT(fres.ok);
    NEO_EXPECT(fres.design.top() != nullptr);

    passes::PassManager pm;
    pm.set_verify_each(true);
    pm.add<passes::ProcLowerPass>();
    pm.add<passes::OptCleanPass>();
    pm.add<passes::BitblastPass>();
    pm.add<passes::OptCleanPass>();
    auto pr = pm.run(fres.design);
    NEO_EXPECT(pr.ok);

    // All 4 * 2 * 4 = 32 storage bits must remain async-reset flip-flops (GAdff), not GDff.
    size_t gadff_cnt = 0;
    size_t gdff_cnt  = 0;
    for (const auto& c : fres.design.top()->cells) {
        if (c.kind == ir::CellKind::GAdff) ++gadff_cnt;
        if (c.kind == ir::CellKind::GDff)  ++gdff_cnt;
    }
    NEO_EXPECT_EQ(gadff_cnt, 32u);
    NEO_EXPECT_EQ(gdff_cnt, 0u);
}

NEO_TEST(opt_clean_priority_mux_and_gf2_xor_tree_balance) {
    // (a) 16-stage linear word-level priority-mux chain -> O(log2 N) tree depth.
    {
        ir::Design design;
        ir::Module& mod = design.add_module("pri16");
        design.top_module = mod.id;
        auto sel = mod.add_wire("sel", 16, ir::PortDir::Input);
        auto y   = mod.add_wire("y",   4,  ir::PortDir::Output);

        ir::SigSpec cur = ir::SigSpec::constant(0, 4);
        for (uint32_t i = 0; i < 16; ++i) {
            auto w = mod.add_temp_wire("m" + std::to_string(i), 4);
            mod.add_anon_cell("pmux", ir::CellKind::Mux, {
                {"A", cur},
                {"B", ir::SigSpec::constant(i, 4)},
                {"S", ir::SigSpec(mod.wire_sig(sel).bit(i))},
                {"Y", mod.wire_sig(w)},
            });
            cur = mod.wire_sig(w);
        }
        mod.connect(mod.wire_sig(y), cur);

        passes::OptCleanConfig cfg;
        cfg.word_level_share = true;
        passes::OptCleanPass opt(cfg);
        auto pr = opt.run(design);
        NEO_EXPECT(pr.ok);

        // Compute max Mux depth across the module: must drop from 16 to <= 6.
        std::unordered_map<ir::WireId, uint32_t> depth;
        for (int pass = 0; pass < 32; ++pass) {
            for (const auto& c : mod.cells) {
                if (c.kind != ir::CellKind::Mux) continue;
                uint32_t d = 0;
                for (const char* pn : {"A", "B", "S"}) {
                    for (const auto& ch : c.port(pn).chunks()) {
                        if (ch.is_wire()) d = std::max(d, depth[*ch.wire]);
                    }
                }
                for (const auto& ch : c.port("Y").chunks()) {
                    if (ch.is_wire()) depth[*ch.wire] = std::max(depth[*ch.wire], d + 1u);
                }
            }
        }
        uint32_t max_d = 0;
        for (const auto& [_, d] : depth) max_d = std::max(max_d, d);
        NEO_EXPECT(max_d >= 4u && max_d <= 6u);
    }

    // (b) 32-stage conditional-XOR GMux(A, ~A, S) chain -> GXor + O(log2 N) balanced XOR tree.
    {
        ir::Design design;
        ir::Module& mod = design.add_module("cxor32");
        design.top_module = mod.id;
        auto d = mod.add_wire("d", 32, ir::PortDir::Input);
        auto e = mod.add_wire("e", 1,  ir::PortDir::Input);
        auto y = mod.add_wire("y", 1,  ir::PortDir::Output);

        ir::SigSpec cur = mod.wire_sig(e);
        for (uint32_t i = 0; i < 32; ++i) {
            auto nw = mod.add_temp_wire("n" + std::to_string(i), 1);
            mod.add_anon_cell("not", ir::CellKind::GNot, {
                {"A", cur}, {"Y", mod.wire_sig(nw)},
            });
            auto mw = mod.add_temp_wire("m" + std::to_string(i), 1);
            mod.add_anon_cell("mux", ir::CellKind::GMux, {
                {"A", cur},
                {"B", mod.wire_sig(nw)},
                {"S", ir::SigSpec(mod.wire_sig(d).bit(i))},
                {"Y", mod.wire_sig(mw)},
            });
            cur = mod.wire_sig(mw);
        }
        mod.connect(mod.wire_sig(y), cur);

        passes::OptCleanPass opt;
        auto pr = opt.run(design);
        NEO_EXPECT(pr.ok);

        size_t gmux_cnt = 0;
        std::unordered_map<ir::WireId, uint32_t> xdepth;
        for (int pass = 0; pass < 40; ++pass) {
            for (const auto& c : mod.cells) {
                if (pass == 0 && c.kind == ir::CellKind::GMux) ++gmux_cnt;
                if (c.kind != ir::CellKind::GXor && c.kind != ir::CellKind::GXnor) continue;
                uint32_t lv = 0;
                for (const char* pn : {"A", "B"}) {
                    const auto b = c.port(pn).bit(0);
                    if (b.is_wire()) lv = std::max(lv, xdepth[*b.wire]);
                }
                const auto yb = c.port("Y").bit(0);
                if (yb.is_wire()) xdepth[*yb.wire] = std::max(xdepth[*yb.wire], lv + 1u);
            }
        }
        uint32_t max_xd = 0;
        for (const auto& [_, lv] : xdepth) max_xd = std::max(max_xd, lv);
        NEO_EXPECT_EQ(gmux_cnt, 0u);
        NEO_EXPECT(max_xd >= 5u && max_xd <= 7u);
    }
}

NEO_TEST(opt_clean_clear_mux_mac_and_cond_neg) {
    ir::Design design;
    ir::Module& mod = design.add_module("mac_cneg");
    design.top_module = mod.id;
    auto acc  = mod.add_wire("acc",  16, ir::PortDir::Input);
    auto prod = mod.add_wire("prod", 16, ir::PortDir::Input);
    auto clr  = mod.add_wire("clr",  1,  ir::PortDir::Input);
    auto neg  = mod.add_wire("neg",  1,  ir::PortDir::Input);
    auto y1   = mod.add_wire("y1",   16, ir::PortDir::Output);
    auto y2   = mod.add_wire("y2",   16, ir::PortDir::Output);

    // Clear-mux MAC: clr ? prod : (acc + prod) -> (clr ? 0 : acc) + prod.
    auto sum_w = mod.add_temp_wire("sum", 16);
    mod.add_anon_cell("add", ir::CellKind::Add, {
        {"A", mod.wire_sig(acc)}, {"B", mod.wire_sig(prod)}, {"Y", mod.wire_sig(sum_w)},
    });
    mod.add_anon_cell("clrmux", ir::CellKind::Mux, {
        {"A", mod.wire_sig(sum_w)}, {"B", mod.wire_sig(prod)},
        {"S", mod.wire_sig(clr)},   {"Y", mod.wire_sig(y1)},
    });

    // Conditional negate: neg ? (0 - acc) : acc -> (acc ^ {16{neg}}) + neg.
    auto neg_w = mod.add_temp_wire("negv", 16);
    mod.add_anon_cell("sub", ir::CellKind::Sub, {
        {"A", ir::SigSpec::constant(0, 16)}, {"B", mod.wire_sig(acc)}, {"Y", mod.wire_sig(neg_w)},
    });
    mod.add_anon_cell("negmux", ir::CellKind::Mux, {
        {"A", mod.wire_sig(acc)}, {"B", mod.wire_sig(neg_w)},
        {"S", mod.wire_sig(neg)}, {"Y", mod.wire_sig(y2)},
    });

    passes::OptCleanConfig cfg;
    cfg.word_level_share = true;
    passes::OptCleanPass opt(cfg);
    auto pr = opt.run(design);
    NEO_EXPECT(pr.ok);

    // After canonicalization, zero Sub cells remain and both outputs are driven by Add cells.
    size_t sub_cnt = 0;
    size_t add_cnt = 0;
    for (const auto& c : mod.cells) {
        if (c.kind == ir::CellKind::Sub) ++sub_cnt;
        if (c.kind == ir::CellKind::Add) ++add_cnt;
    }
    NEO_EXPECT_EQ(sub_cnt, 0u);
    NEO_EXPECT_EQ(add_cnt, 2u);
}

NEO_TEST(slang_blocking_dynamic_element_select_ssa_and_negated_mul_dp_op_cec) {
    // (a) Blocking dynamic ElementSelect inside always_comb must update SSA blocking_env_
    //     so subsequent reads in the same block match exact RTL semantics (NoC req_mat pattern).
    const auto sv_ssa = std::filesystem::temp_directory_path() / "neo_test_blocking_dyn_ssa.sv";
    {
        std::ofstream ofs(sv_ssa);
        ofs << R"SV(
            module dyn_ssa (
                input  logic [1:0] dst0, dst1,
                input  logic       v0, v1,
                output logic [3:0] row0, row1, row2, row3
            );
                logic [1:0] mat [0:3];
                always_comb begin
                    for (int i = 0; i < 4; i++) mat[i] = 2'b00;
                    if (v0) mat[dst0][0] = 1'b1;
                    if (v1) mat[dst1][1] = 1'b1;
                    row0 = {2'b00, mat[0]};
                    row1 = {2'b00, mat[1]};
                    row2 = {2'b00, mat[2]};
                    row3 = {2'b00, mat[3]};
                end
            endmodule
        )SV";
    }
    const auto sv_ref = std::filesystem::temp_directory_path() / "neo_test_blocking_dyn_ref.sv";
    {
        std::ofstream ofs(sv_ref);
        ofs << R"SV(
            module dyn_ssa (
                input  logic [1:0] dst0, dst1,
                input  logic       v0, v1,
                output logic [3:0] row0, row1, row2, row3
            );
                assign row0 = {2'b00, v1 && (dst1 == 2'd0), v0 && (dst0 == 2'd0)};
                assign row1 = {2'b00, v1 && (dst1 == 2'd1), v0 && (dst0 == 2'd1)};
                assign row2 = {2'b00, v1 && (dst1 == 2'd2), v0 && (dst0 == 2'd2)};
                assign row3 = {2'b00, v1 && (dst1 == 2'd3), v0 && (dst0 == 2'd3)};
            endmodule
        )SV";
    }
    frontend::SlangFrontend fe;
    frontend::FrontendOptions o1, o2;
    o1.files = {sv_ssa.string()};
    o2.files = {sv_ref.string()};
    auto f1 = fe.load(o1);
    auto f2 = fe.load(o2);
    std::error_code ec;
    std::filesystem::remove(sv_ssa, ec);
    std::filesystem::remove(sv_ref, ec);
    NEO_EXPECT(f1.ok && f2.ok);

    auto lower = [](ir::Design& d) {
        passes::PassManager pm;
        pm.add<passes::ProcLowerPass>();
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        return pm.run(d).ok;
    };
    NEO_EXPECT(lower(f1.design) && lower(f2.design));
    auto eq1 = formal::check_equiv(f2.design, f1.design);
    NEO_EXPECT_EQ(eq1.status, formal::EquivStatus::Equivalent);

    // (b) Negated-multiplier DP_OP CSA fusion (`a*b - c*d + bias`) matches unfused reference.
    //     3x3 signed operands keep SAT-CEC instant (<0.1s) while `negate=true` exercises the
    //     exact Radix-4 Booth negated partial-product path!
    const auto sv_fft = std::filesystem::temp_directory_path() / "neo_test_neg_mul_dpop.sv";
    {
        std::ofstream ofs(sv_fft);
        ofs << R"SV(
            module neg_mul_dpop (
                input  logic signed [2:0] a, b, c, d,
                input  logic signed [6:0] bias,
                output logic signed [6:0] y
            );
                logic signed [5:0] p0, p1;
                assign p0 = a * b;
                assign p1 = c * d;
                assign y  = {{1{p0[5]}}, p0} - {{1{p1[5]}}, p1} + bias;
            endmodule
        )SV";
    }
    frontend::FrontendOptions o3;
    o3.files = {sv_fft.string()};
    auto f_fused   = fe.load(o3);
    auto f_unfused = fe.load(o3);
    std::filesystem::remove(sv_fft, ec);
    NEO_EXPECT(f_fused.ok && f_unfused.ok);

    passes::PassManager pm_fused;
    pm_fused.add<passes::OptCleanPass>();
    pm_fused.add<passes::BitblastPass>(); // max_fused_muls = 5 (fuses both +p0 and -p1!)
    pm_fused.add<passes::OptCleanPass>();
    NEO_EXPECT(pm_fused.run(f_fused.design).ok);

    passes::BitblastConfig bb_unfused;
    bb_unfused.max_fused_muls = 0;
    passes::PassManager pm_unfused;
    pm_unfused.add<passes::OptCleanPass>();
    pm_unfused.add<passes::BitblastPass>(bb_unfused);
    pm_unfused.add<passes::OptCleanPass>();
    NEO_EXPECT(pm_unfused.run(f_unfused.design).ok);

    auto eq2 = formal::check_equiv(f_unfused.design, f_fused.design);
    NEO_EXPECT_EQ(eq2.status, formal::EquivStatus::Equivalent);
    NEO_EXPECT_EQ(eq2.checked_output_bits, 7u);
}
#endif
