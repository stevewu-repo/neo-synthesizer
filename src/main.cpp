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

#include "neo/backend/verilog_writer.hpp"
#include "neo/formal/cec.hpp"
#include "neo/formal/guidance.hpp"
#include "neo/formal/smt2_writer.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/ir/printer.hpp"
#include "neo/ir/verifier.hpp"
#include "neo/passes/aig_opt.hpp"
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
#include "neo/tcl/tcl_shell.hpp"
#include "neo/tech/liberty.hpp"

#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace neo;

ir::Design build_demo_counter() {
    ir::Design design;
    ir::Module& mod = design.add_module("counter4");
    design.top_module = mod.id;

    auto clk = mod.add_wire("clk", 1, ir::PortDir::Input);
    auto rst = mod.add_wire("rst", 1, ir::PortDir::Input);
    auto en  = mod.add_wire("en",  1, ir::PortDir::Input);
    auto q   = mod.add_wire("q",   4, ir::PortDir::Output);

    auto q_plus_1 = mod.add_temp_wire("inc", 4);
    mod.add_anon_cell("add", ir::CellKind::Add, {
        {"A", mod.wire_sig(q)},
        {"B", ir::SigSpec::constant(1, 4)},
        {"Y", mod.wire_sig(q_plus_1)},
    });

    ir::Process proc;
    proc.name = "$proc_counter";

    auto sw_rst = std::make_unique<ir::ProcSwitch>();
    sw_rst->cond = mod.wire_sig(rst);

    ir::ProcCase rst_true;
    rst_true.compare.push_back(ir::SigSpec::constant(1, 1));
    rst_true.body.push_back(ir::ProcAssign{mod.wire_sig(q), ir::SigSpec::constant(0, 4)});
    sw_rst->cases.push_back(std::move(rst_true));

    ir::ProcCase rst_false;
    auto sw_en = std::make_unique<ir::ProcSwitch>();
    sw_en->cond = mod.wire_sig(en);
    ir::ProcCase en_true;
    en_true.compare.push_back(ir::SigSpec::constant(1, 1));
    en_true.body.push_back(ir::ProcAssign{mod.wire_sig(q), mod.wire_sig(q_plus_1)});
    sw_en->cases.push_back(std::move(en_true));
    rst_false.body.push_back(std::move(sw_en));
    sw_rst->cases.push_back(std::move(rst_false));

    proc.root_body.push_back(std::move(sw_rst));

    ir::ProcSync sync;
    sync.kind   = ir::SyncKind::Posedge;
    sync.signal = mod.wire_sig(clk);
    sync.actions.push_back(ir::ProcAssign{mod.wire_sig(q), mod.wire_sig(q)});
    proc.syncs.push_back(std::move(sync));

    mod.add_process(std::move(proc));
    return design;
}

void print_usage() {
    std::cout << "Neo Synthesizer (RTL -> Generic Gates / ASIC Liberty + AIG Opt + STA + Formal CEC + Tcl/SDC)\n"
              << "Usage:\n"
              << "  neo -f <script.tcl>        Run a Synopsys DC / Tcl synthesis script\n"
              << "  neo shell [script.tcl]     Launch interactive Tcl shell (or run script)\n"
              << "  neo demo [--dump-ir] [--aig] [--liberty lib.lib] [--sdc file.sdc] [--dont-use glob] [--clock-period ns] [--stat] [--verify] [-o out.v]\n"
              << "  neo synth <file.sv...> [-t top] [-o out.v] [--aig] [--liberty lib.lib] [--sdc file.sdc] [--dont-use glob] [--clock-period ns] [--stat] [--verify] [--emit-svf out.svf] [--emit-fm out.tcl]\n"
              << "  neo equiv <gold.sv> <gate.sv> [-t top]\n"
              << "\n"
              << "Frontend support:\n"
              << "  slang: " << (frontend::SlangFrontend::is_available() ? "enabled" : "disabled")
              << "\n";
}

bool lower_to_gates(ir::Design& design, bool run_opt) {
    passes::PassManager pm;
    pm.set_verify_each(true);
    pm.add<passes::FlattenPass>();
    pm.add<passes::ProcLowerPass>();
    if (run_opt) pm.add<passes::OptCleanPass>();
    pm.add<passes::BitblastPass>();
    if (run_opt) pm.add<passes::OptCleanPass>();
    auto pr = pm.run(design);
    for (const auto& w : pr.warnings) std::cerr << "warning: " << w << "\n";
    if (!pr.ok) {
        for (const auto& e : pr.errors) std::cerr << "error: " << e << "\n";
        return false;
    }
    return true;
}

struct PipelineOptions {
    bool dump_ir = false;
    bool run_aig = false;
    bool verify_equiv = false;
    bool emit_cell_defs = false;
    bool print_stat = false;
    bool delay_map = false;
    double clock_period_ns = 1.0;
    bool clock_period_set = false;
    uint32_t max_fanout = 32;
    bool max_fanout_set = false;
    std::string liberty_path;
    std::string sdc_path;
    std::vector<std::string> dont_use_patterns;
    std::vector<std::string> rtl_files;
    std::string smt2_path;
    std::string svf_path;
    std::string fm_tcl_path;
    std::string out_path;
};

int run_pipeline(ir::Design& design, const PipelineOptions& opts) {
    if (opts.dump_ir) {
        std::cout << "=== RTL IR (initial) ===\n" << ir::dump_ir(design) << "\n";
    }

    auto vr = ir::verify(design);
    if (!vr.ok) {
        for (const auto& e : vr.errors) std::cerr << "IR verify error: " << e << "\n";
        return 1;
    }

    // Parse optional SDC constraints against the elaborated design ports.
    std::optional<sta::TimingConstraints> sdc_constraints;
    if (!opts.sdc_path.empty()) {
        tcl::TclShell sdc_shell(&std::cerr, &std::cerr);
        sdc_shell.attach_design(design);
        auto sr = sdc_shell.eval_file(opts.sdc_path);
        if (!sr.ok) {
            std::cerr << "SDC error: " << sr.error << "\n";
            return 1;
        }
        sdc_constraints = sdc_shell.constraints();
        std::cerr << "[SDC] Loaded constraints from " << opts.sdc_path
                  << " (" << sdc_constraints->clocks.size() << " clock(s), "
                  << sdc_constraints->ports.size() << " port constraint(s), "
                  << sdc_constraints->exceptions.size() << " exception(s))\n";
    }

    // Load Liberty library if requested.
    std::optional<tech::LibertyLibrary> lib;
    if (!opts.liberty_path.empty()) {
        std::string lerr;
        lib = tech::LibertyLibrary::parse_file(opts.liberty_path, &lerr);
        if (!lib) {
            std::cerr << "error: " << lerr << "\n";
            return 1;
        }
        std::cerr << "[LIB] Loaded Liberty '" << lib->name << "' ("
                  << lib->cells.size() << " cells)\n";
        for (const auto& pat : opts.dont_use_patterns) {
            uint32_t cnt = lib->apply_dont_use(pat);
            std::cerr << "[LIB] Applied dont_use '" << pat << "' (" << cnt << " cells excluded)\n";
        }
        if (sdc_constraints.has_value()) {
            for (const auto& pat : sdc_constraints->dont_use_patterns) {
                uint32_t cnt = lib->apply_dont_use(pat);
                if (cnt > 0) {
                    std::cerr << "[LIB] Applied SDC dont_use '" << pat
                              << "' (" << cnt << " cells excluded)\n";
                }
            }
        }
    }

    formal::GuidanceLog guidance;

    // Stage 1: flatten hierarchy and lower processes to word-level RTL
    {
        passes::PassManager pm;
        pm.set_verify_each(true);
        pm.add<passes::FlattenPass>(&guidance);
        pm.add<passes::ProcLowerPass>();
        auto pr = pm.run(design);
        if (!pr.ok) {
            for (const auto& e : pr.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
    }

    ir::Design word_rtl_snapshot;
    if (!opts.smt2_path.empty()) {
        word_rtl_snapshot = design;
    }

    // Stage 2: bitblast to generic 1-bit gates + constant propagation
    {
        passes::PassManager pm;
        pm.set_verify_each(true);
        pm.add<passes::OptCleanPass>();
        pm.add<passes::BitblastPass>();
        pm.add<passes::OptCleanPass>();
        auto pr = pm.run(design);
        if (!pr.ok) {
            for (const auto& e : pr.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
    }

    ir::Design pre_opt_gates_snapshot;
    if (opts.verify_equiv) {
        pre_opt_gates_snapshot = design;
    }

    // Stage 3: post-bitblast optimization (AIG opt + opt_clean)
    if (opts.run_aig && !lib.has_value()) {
        passes::AigOptPass aig_pass;
        auto pr = aig_pass.run(design);
        if (!pr.ok) {
            for (const auto& e : pr.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
        const auto& st = aig_pass.last_stats();
        std::cerr << "[AIG] ANDs: " << st.ands_before << " -> " << st.ands_after
                  << ", depth: " << st.depth_before << " -> " << st.depth_after
                  << " (fraig merges: " << st.fraig_merges
                  << ", cut rewrites: " << st.cut_rewrites << ")\n";
    }

    // Stage 4: Structural FA/HA extraction + ASIC Liberty technology mapping + STA-guided gate sizing
    if (lib.has_value()) {
        if (lib->find_full_adder().has_value() || lib->find_half_adder().has_value()) {
            passes::ExtractFaPass efa;
            auto epr = efa.run(design);
            if (!epr.ok) {
                for (const auto& e : epr.errors) std::cerr << "extract_fa error: " << e << "\n";
                return 1;
            }
            const auto& es = efa.last_stats();
            if (es.extracted_fas > 0 || es.extracted_has > 0) {
                std::cerr << "[FA] Extracted " << es.extracted_fas << " full adders, "
                          << es.extracted_has << " half adders\n";
                passes::OptCleanPass clean;
                auto cpr = clean.run(design);
                if (!cpr.ok) {
                    for (const auto& e : cpr.errors) std::cerr << "opt_clean error: " << e << "\n";
                    return 1;
                }
            }
        }

        passes::TechmapConfig tcfg;
        tcfg.objective = opts.delay_map ? passes::TechmapObjective::Delay
                                        : passes::TechmapObjective::Area;
        tcfg.run_aig_opt = true;
        const double eff_clk =
            (sdc_constraints && !opts.clock_period_set)
                ? sdc_constraints->effective_clock_period(opts.clock_period_ns)
                : opts.clock_period_ns;
        const double eff_unc = sdc_constraints ? sdc_constraints->effective_setup_uncertainty() : 0.0;
        tcfg.target_delay_ns = std::max(0.1, eff_clk - eff_unc - 0.05);
        passes::TechmapPass tm(*lib, tcfg, &guidance);
        auto pr = tm.run(design);
        if (!pr.ok) {
            for (const auto& e : pr.errors) std::cerr << "techmap error: " << e << "\n";
            return 1;
        }
        const auto& ms = tm.last_stats();
        if (ms.mapped_fa_cells > 0 || ms.mapped_ha_cells > 0) {
            std::cerr << "[MAP] Mapped " << ms.mapped_comb_cells << " comb ("
                      << ms.mapped_fa_cells << " FA, " << ms.mapped_ha_cells << " HA), "
                      << ms.mapped_seq_cells << " seq cells\n";
        }

        passes::HfnBufferConfig hcfg;
        hcfg.max_fanout = (!opts.max_fanout_set && sdc_constraints && sdc_constraints->max_fanout)
                              ? *sdc_constraints->max_fanout
                              : opts.max_fanout;
        passes::HfnBufferPass hfn(*lib, hcfg);
        auto hpr = hfn.run(design);
        if (!hpr.ok) {
            for (const auto& e : hpr.errors) std::cerr << "hfn_buffer error: " << e << "\n";
            return 1;
        }
        const auto& hs = hfn.last_stats();
        if (hs.buffers_inserted > 0) {
            std::cerr << "[HFN] Buffered " << hs.nets_buffered << " high-fanout nets ("
                      << hs.buffers_inserted << " buffers, max fanout: "
                      << hs.max_fanout_before << " -> " << hs.max_fanout_after << ")\n";
        }

        passes::TimingOptConfig topt_cfg;
        topt_cfg.sta_cfg.clock_period_ns = opts.clock_period_ns;
        if (sdc_constraints.has_value()) {
            topt_cfg.sta_cfg.constraints = sdc_constraints;
            if (!opts.clock_period_set) {
                topt_cfg.sta_cfg.clock_period_ns =
                    sdc_constraints->effective_clock_period(opts.clock_period_ns);
            }
        }
        passes::TimingOptPass topt(*lib, topt_cfg);
        auto tpr = topt.run(design);
        if (!tpr.ok) {
            for (const auto& e : tpr.errors) std::cerr << "timing_opt error: " << e << "\n";
            return 1;
        }
        const auto& ts = topt.last_stats();
        if (ts.upsized_cells > 0 || ts.downsized_cells > 0 ||
            ts.pin_swaps > 0 || ts.cloned_cells > 0) {
            std::cerr << "[TIMING] Opt: upsized=" << ts.upsized_cells
                      << ", downsized=" << ts.downsized_cells
                      << ", pin_swaps=" << ts.pin_swaps
                      << ", cloned=" << ts.cloned_cells
                      << ", arrival: " << ts.arrival_before_ns << " -> " << ts.arrival_after_ns
                      << " ns, slack: " << ts.slack_before_ns << " -> " << ts.slack_after_ns
                      << " ns, area: " << ts.area_before << " -> " << ts.area_after << " um^2\n";
        }
        if (opts.print_stat && design.top()) {
            auto rep = sta::analyze(*design.top(), *lib, topt_cfg.sta_cfg);
            std::cerr << rep.to_string();
        }
    } else {
        passes::PassManager pm;
        pm.set_verify_each(true);
        pm.add<passes::OptCleanPass>();
        auto pr = pm.run(design);
        if (!pr.ok) {
            for (const auto& e : pr.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
    }

    if (opts.verify_equiv) {
        auto eq = formal::check_equiv(pre_opt_gates_snapshot, design,
                                      lib.has_value() ? &(*lib) : nullptr);
        if (eq.status == formal::EquivStatus::Equivalent) {
            std::cerr << "[CEC] PROVEN EQUIVALENT (UNSAT) — "
                      << eq.checked_output_bits << " output bits, "
                      << eq.checked_dff_bits << " DFF bits, "
                      << eq.num_sat_vars << " SAT vars, "
                      << eq.num_sat_clauses << " clauses\n";
        } else if (eq.status == formal::EquivStatus::NotEquivalent) {
            std::cerr << "[CEC] FAILED: NOT EQUIVALENT (SAT)\n"
                      << eq.counterexample.to_string();
            return 2;
        } else {
            for (const auto& e : eq.errors) std::cerr << "[CEC] error: " << e << "\n";
            return 1;
        }
    }

    if (!opts.smt2_path.empty() && word_rtl_snapshot.top() && design.top()) {
        std::ofstream smt_ofs(opts.smt2_path);
        std::string smt_err;
        if (!smt_ofs || !formal::write_smt2_equiv(smt_ofs, *word_rtl_snapshot.top(),
                                                  *design.top(), &smt_err)) {
            std::cerr << "error writing SMT-LIB2 proof: " << smt_err << "\n";
            return 1;
        }
        std::cerr << "[SMT2] Wrote word-level vs gate-level equivalence proof to "
                  << opts.smt2_path << "\n";
    }

    if (!opts.svf_path.empty() || !opts.fm_tcl_path.empty()) {
        formal::FormalityOptions fm_opts;
        fm_opts.rtl_files         = opts.rtl_files;
        fm_opts.top_module        = design.top() ? design.top()->name : "";
        fm_opts.impl_verilog_path = opts.out_path;
        fm_opts.liberty_path      = opts.liberty_path;
        fm_opts.svf_path          = opts.svf_path;

        if (!opts.svf_path.empty()) {
            std::ofstream svf_ofs(opts.svf_path);
            if (!svf_ofs) {
                std::cerr << "error: cannot open SVF output: " << opts.svf_path << "\n";
                return 1;
            }
            formal::write_svf(svf_ofs, guidance, design, fm_opts);
            std::cerr << "[SVF] Wrote Formality ASCII SVF guidance ("
                      << guidance.ungroups.size() << " ungroups, "
                      << guidance.reg_maps.size() << " register maps) to "
                      << opts.svf_path << "\n";
        }
        if (!opts.fm_tcl_path.empty()) {
            std::ofstream fm_ofs(opts.fm_tcl_path);
            if (!fm_ofs) {
                std::cerr << "error: cannot open Formality Tcl output: " << opts.fm_tcl_path << "\n";
                return 1;
            }
            formal::write_formality_tcl(fm_ofs, guidance, design, fm_opts);
            std::cerr << "[FM] Wrote Formality verification script to "
                      << opts.fm_tcl_path << "\n";
        }
    }

    if (opts.dump_ir) {
        std::cout << "=== Mapped Netlist IR ===\n" << ir::dump_ir(design) << "\n";
    }

    backend::VerilogWriterOptions wopts;
    wopts.emit_generic_cell_defs = opts.emit_cell_defs;
    std::string verilog = backend::to_verilog(design, wopts);

    if (opts.out_path.empty()) {
        std::cout << verilog;
    } else {
        std::ofstream ofs(opts.out_path);
        if (!ofs) {
            std::cerr << "error: cannot open output file: " << opts.out_path << "\n";
            return 1;
        }
        ofs << verilog;
        std::cout << "Wrote netlist to " << opts.out_path << "\n";
    }
    return 0;
}

int run_equiv_cmd(const frontend::FrontendOptions& opts) {
    if (opts.files.size() != 2) {
        std::cerr << "usage: neo equiv <gold.sv> <gate.sv> [-t top]\n";
        return 1;
    }
    frontend::SlangFrontend fe;
    frontend::FrontendOptions gold_opts = opts;
    gold_opts.files = {opts.files[0]};
    frontend::FrontendOptions gate_opts = opts;
    gate_opts.files = {opts.files[1]};

    auto gold_res = fe.load(gold_opts);
    if (!gold_res.ok) {
        for (const auto& e : gold_res.errors) std::cerr << "gold error: " << e << "\n";
        return 1;
    }
    auto gate_res = fe.load(gate_opts);
    if (!gate_res.ok) {
        for (const auto& e : gate_res.errors) std::cerr << "gate error: " << e << "\n";
        return 1;
    }

    if (!lower_to_gates(gold_res.design, true) || !lower_to_gates(gate_res.design, true)) {
        return 1;
    }

    auto eq = formal::check_equiv(gold_res.design, gate_res.design);
    if (eq.status == formal::EquivStatus::Equivalent) {
        std::cout << "EQUIVALENT (UNSAT) — checked "
                  << eq.checked_output_bits << " output bits and "
                  << eq.checked_dff_bits << " DFF bits ("
                  << eq.num_sat_vars << " SAT vars, "
                  << eq.num_sat_clauses << " clauses)\n";
        return 0;
    }
    if (eq.status == formal::EquivStatus::NotEquivalent) {
        std::cout << "NOT EQUIVALENT (SAT)\n" << eq.counterexample.to_string();
        return 2;
    }
    for (const auto& e : eq.errors) std::cerr << "equiv error: " << e << "\n";
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 0;
    }

    std::string cmd = argv[1];
    if (cmd == "-f" || cmd == "shell") {
        tcl::TclShell sh;
        if (cmd == "-f") {
            if (argc < 3) {
                std::cerr << "usage: neo -f <script.tcl>\n";
                return 1;
            }
            auto r = sh.eval_file(argv[2]);
            if (!r.ok) {
                std::cerr << "Error: " << r.error << "\n";
                return 1;
            }
            return 0;
        }
        if (argc >= 3) {
            auto r = sh.eval_file(argv[2]);
            if (!r.ok) {
                std::cerr << "Error: " << r.error << "\n";
                return 1;
            }
            return 0;
        }
        return sh.run_repl();
    }

    PipelineOptions popts;
    frontend::FrontendOptions fopts;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--dump-ir") {
            popts.dump_ir = true;
        } else if (arg == "--aig") {
            popts.run_aig = true;
        } else if (arg == "--verify") {
            popts.verify_equiv = true;
        } else if (arg == "--emit-cell-defs") {
            popts.emit_cell_defs = true;
        } else if (arg == "--stat") {
            popts.print_stat = true;
        } else if (arg == "--delay") {
            popts.delay_map = true;
        } else if (arg == "--liberty" && i + 1 < argc) {
            popts.liberty_path = argv[++i];
        } else if (arg == "--sdc" && i + 1 < argc) {
            popts.sdc_path = argv[++i];
        } else if (arg == "--dont-use" && i + 1 < argc) {
            popts.dont_use_patterns.push_back(argv[++i]);
        } else if (arg == "--clock-period" && i + 1 < argc) {
            popts.clock_period_ns = std::stod(argv[++i]);
            popts.clock_period_set = true;
        } else if (arg == "--max-fanout" && i + 1 < argc) {
            popts.max_fanout = static_cast<uint32_t>(std::stoul(argv[++i]));
            popts.max_fanout_set = true;
        } else if (arg == "--emit-smt2" && i + 1 < argc) {
            popts.smt2_path = argv[++i];
        } else if (arg == "--emit-svf" && i + 1 < argc) {
            popts.svf_path = argv[++i];
        } else if (arg == "--emit-fm" && i + 1 < argc) {
            popts.fm_tcl_path = argv[++i];
        } else if (arg == "-o" && i + 1 < argc) {
            popts.out_path = argv[++i];
        } else if (arg == "-t" && i + 1 < argc) {
            fopts.top_module = argv[++i];
        } else if (arg == "-I" && i + 1 < argc) {
            fopts.include_dirs.push_back(argv[++i]);
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else {
            fopts.files.push_back(arg);
        }
    }

    if (cmd == "demo") {
        auto design = build_demo_counter();
        return run_pipeline(design, popts);
    }

    if (cmd == "synth") {
        popts.rtl_files = fopts.files;
        frontend::SlangFrontend fe;
        auto fres = fe.load(fopts);
        for (const auto& w : fres.warnings) std::cerr << "warning: " << w << "\n";
        if (!fres.ok) {
            for (const auto& e : fres.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
        return run_pipeline(fres.design, popts);
    }

    if (cmd == "equiv") {
        return run_equiv_cmd(fopts);
    }

    print_usage();
    return 1;
}
