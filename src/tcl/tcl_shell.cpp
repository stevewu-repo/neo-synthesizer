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

#include "neo/tcl/tcl_shell.hpp"

#include "neo/backend/verilog_writer.hpp"
#include "neo/formal/cec.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/ir/verifier.hpp"
#include "neo/passes/bitblast.hpp"
#include "neo/passes/extract_fa.hpp"
#include "neo/passes/flatten.hpp"
#include "neo/passes/hfn_buffer.hpp"
#include "neo/passes/opt_clean.hpp"
#include "neo/passes/pass.hpp"
#include "neo/passes/proc_lower.hpp"
#include "neo/passes/techmap.hpp"
#include "neo/passes/timing_opt.hpp"

#include <tcl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace neo::tcl {

namespace {

namespace fs = std::filesystem;

constexpr const char* kExitSentinel = "__NEO_TCL_EXIT__";
std::atomic<bool> g_gui_sigint{false};
void gui_sigint_handler(int) { g_gui_sigint.store(true); }

struct CmdCtx {
    TclShell* shell = nullptr;
    std::string name;
};

int tcl_cmd_trampoline(ClientData clientData,
                       Tcl_Interp* interp,
                       int objc,
                       Tcl_Obj* const objv[]) {
    auto* ctx = static_cast<CmdCtx*>(clientData);
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(objc));
    for (int i = 0; i < objc; ++i) {
        int len = 0;
        const char* s = Tcl_GetStringFromObj(objv[i], &len);
        args.emplace_back(s ? s : "", static_cast<size_t>(len));
    }

    std::string result;
    int code = ctx->shell->dispatch_command(ctx->name, args, result);
    Tcl_SetObjResult(interp, Tcl_NewStringObj(result.data(), static_cast<int>(result.size())));
    return code;
}

void tcl_cmd_delete(ClientData clientData) {
    delete static_cast<CmdCtx*>(clientData);
}

bool parse_double(const std::string& s, double& out) {
    try {
        size_t pos = 0;
        out = std::stod(s, &pos);
        return pos == s.size();
    } catch (...) {
        return false;
    }
}

bool parse_int(const std::string& s, int& out) {
    try {
        size_t pos = 0;
        out = std::stoi(s, &pos);
        return pos == s.size();
    } catch (...) {
        return false;
    }
}

std::string strip_lib_prefix(const std::string& pat) {
    auto slash = pat.rfind('/');
    return slash == std::string::npos ? pat : pat.substr(slash + 1);
}

} // namespace

TclShell::TclShell(std::ostream* out, std::ostream* err) : out_(out), err_(err) {
    interp_ = Tcl_CreateInterp();
    Tcl_Init(interp_);
    register_commands();
}

TclShell::~TclShell() {
    if (interp_) {
        Tcl_DeleteInterp(interp_);
        interp_ = nullptr;
    }
}

void TclShell::attach_design(ir::Design design) {
    design_ = std::move(design);
    has_design_ = (design_.top() != nullptr);
    if (has_design_) top_module_ = design_.top()->name;
    is_compiled_ = false;
    hier_snapshot_.reset();
    last_sta_.reset();
}

void TclShell::attach_library(tech::LibertyLibrary lib) {
    lib_ = std::move(lib);
}

void TclShell::register_commands() {
    static const std::vector<std::string> kCommands = {
        // Variables & environment
        "set_app_var", "get_app_var", "set_host_options", "set_svf",
        "define_design_lib", "suppress_message", "set_units", "redirect", "source",
        // Library & design loading
        "read_liberty", "analyze", "elaborate", "read_file",
        "read_verilog", "read_sverilog", "current_design", "link", "uniquify", "check_design",
        // Collections
        "get_ports", "all_inputs", "all_outputs", "get_clocks", "all_clocks",
        "get_cells", "all_registers", "get_lib_cells", "get_nets",
        "remove_from_collection", "add_to_collection", "sizeof_collection",
        "get_object_name", "load_of",
        // SDC constraints
        "create_clock", "create_generated_clock", "set_clock_groups",
        "set_clock_latency", "set_clock_uncertainty", "set_clock_transition",
        "set_input_delay", "set_output_delay", "set_input_transition",
        "set_driving_cell", "set_load", "set_max_fanout", "set_max_transition",
        "set_wire_load_model", "set_wire_load_mode", "set_wire_load_selection_group",
        "set_max_capacitance", "set_max_area", "set_dont_use",
        "set_fix_multiple_port_nets",
        "set_false_path", "set_multicycle_path", "set_max_delay", "set_min_delay",
        "set_case_analysis", "set_disable_timing", "set_switching_activity",
        "set_max_time_borrow",
        "group_path",
        "read_sdc",
        // Synthesis & formal
        "compile", "compile_ultra", "change_names", "verify_equiv",
        // Reports & output
        "report_area", "report_timing", "report_qor", "report_units",
        "report_clocks", "report_constraints", "report_constraint", "report_power",
        "write", "write_file", "write_verilog", "write_svf", "write_sdc",
        "start_gui", "stop_gui",
        // Lifecycle
        "exit", "quit",
    };

    for (const auto& name : kCommands) {
        auto* ctx = new CmdCtx{this, name};
        Tcl_CreateObjCommand(interp_, name.c_str(), tcl_cmd_trampoline, ctx, tcl_cmd_delete);
    }
}

std::string TclShell::make_collection(Collection::Kind kind, std::vector<std::string> items) {
    std::string handle = "_neo_col_" + std::to_string(next_col_id_++);
    collections_.emplace(handle, Collection{kind, std::move(items)});
    return handle;
}

std::vector<std::string> TclShell::split_tcl_list(const std::string& s) const {
    std::vector<std::string> out;
    int argc = 0;
    const char** argv = nullptr;
    if (Tcl_SplitList(interp_, s.c_str(), &argc, &argv) == TCL_OK && argv) {
        for (int i = 0; i < argc; ++i) {
            if (argv[i] && argv[i][0] != '\0') out.emplace_back(argv[i]);
        }
        Tcl_Free(reinterpret_cast<char*>(argv));
    } else if (!s.empty()) {
        out.push_back(s);
    }
    return out;
}

std::vector<std::string> TclShell::expand_arg_items(const std::string& arg) const {
    if (auto it = collections_.find(arg); it != collections_.end()) {
        return it->second.items;
    }
    std::vector<std::string> out;
    for (const auto& tok : split_tcl_list(arg)) {
        if (auto it = collections_.find(tok); it != collections_.end()) {
            out.insert(out.end(), it->second.items.begin(), it->second.items.end());
        } else {
            out.push_back(tok);
        }
    }
    return out;
}

std::string TclShell::resolve_file_path(const std::string& raw_path) const {
    if (raw_path.empty()) return raw_path;
    if (fs::exists(raw_path)) return raw_path;

    // Check relative to currently sourced script directory.
    if (!script_dir_.empty()) {
        fs::path cand = fs::path(script_dir_) / raw_path;
        if (fs::exists(cand)) return cand.string();
    }

    // Check Synopsys search_path variable.
    const char* sp = Tcl_GetVar(interp_, "search_path", TCL_GLOBAL_ONLY);
    if (sp && sp[0] != '\0') {
        for (const auto& dir : split_tcl_list(sp)) {
            fs::path cand = fs::path(dir) / raw_path;
            if (fs::exists(cand)) return cand.string();
        }
    }
    return raw_path;
}

bool TclShell::ensure_libraries_loaded(std::ostream& os, std::string& err_out) {
    if (lib_.has_value()) {
        for (const auto& pat : constraints_.dont_use_patterns) {
            lib_->apply_dont_use(pat);
        }
        return true;
    }

    std::vector<std::string> lib_paths;
    auto collect_var = [&](const char* vname) {
        const char* v = Tcl_GetVar(interp_, vname, TCL_GLOBAL_ONLY);
        if (!v || v[0] == '\0') return;
        for (const auto& item : split_tcl_list(v)) {
            if (item == "*" || item.empty()) continue;
            if (std::find(lib_paths.begin(), lib_paths.end(), item) == lib_paths.end()) {
                lib_paths.push_back(item);
            }
        }
    };
    collect_var("target_library");
    collect_var("link_library");

    if (lib_paths.empty()) {
        err_out = "no Liberty library loaded (set target_library or call read_liberty)";
        return false;
    }

    uint32_t loaded_files = 0;
    for (const auto& raw : lib_paths) {
        std::string path = resolve_file_path(raw);
        // Auto-resolve Synopsys binary .db -> Liberty ASCII .lib when a sibling .lib exists!
        if (path.size() >= 3 && path.substr(path.size() - 3) == ".db") {
            std::string lib_cand = path.substr(0, path.size() - 3) + ".lib";
            std::string resolved_lib = resolve_file_path(lib_cand);
            if (fs::exists(resolved_lib)) {
                os << "[LIB] Resolved .db -> .lib: " << resolved_lib << "\n";
                path = resolved_lib;
            } else {
                // Also try filename-only lookup in search_path with .lib extension.
                std::string fname = fs::path(lib_cand).filename().string();
                std::string resolved_fname = resolve_file_path(fname);
                if (fs::exists(resolved_fname)) {
                    os << "[LIB] Resolved .db -> .lib via search_path: " << resolved_fname << "\n";
                    path = resolved_fname;
                } else {
                    if (err_) {
                        *err_ << "Warning: skipping binary Synopsys .db '" << raw
                              << "' (no matching .lib found)\n";
                    }
                    continue;
                }
            }
        }

        if (!fs::exists(path)) {
            if (err_) *err_ << "Warning: library file not found: " << path << "\n";
            continue;
        }

        std::string lerr;
        auto parsed = tech::LibertyLibrary::parse_file(path, &lerr);
        if (!parsed) {
            err_out = "failed to parse Liberty '" + path + "': " + lerr;
            return false;
        }
        if (!lib_.has_value()) {
            os << "[LIB] Loaded Liberty '" << parsed->name << "' ("
               << parsed->cells.size() << " cells) from " << path << "\n" << std::flush;
            lib_ = std::move(*parsed);
        } else {
            uint32_t added = lib_->merge_from(std::move(*parsed));
            os << "[LIB] Merged +" << added << " cells from " << path
               << " (total: " << lib_->cells.size() << " cells)\n" << std::flush;
        }
        ++loaded_files;
    }

    if (loaded_files == 0 || !lib_.has_value()) {
        err_out = "failed to load any Liberty (.lib) file from target_library/link_library";
        return false;
    }

    for (const auto& pat : constraints_.dont_use_patterns) {
        uint32_t cnt = lib_->apply_dont_use(pat);
        if (cnt > 0) {
            os << "[LIB] Applied dont_use '" << pat << "' (" << cnt << " cells excluded)\n";
        }
    }
    return true;
}

bool TclShell::ensure_sta_report(std::string& err_out) {
    if (!has_design_ || !design_.top()) {
        err_out = "no current design elaborated";
        return false;
    }
    if (!lib_.has_value()) {
        err_out = "no Liberty library loaded";
        return false;
    }
    sta::StaConfig scfg;
    scfg.constraints = constraints_;
    scfg.clock_period_ns = constraints_.effective_clock_period(1.0);
    scfg.wire_load_model =
        constraints_.wire_load_model.empty() ? "auto" : constraints_.wire_load_model;
    scfg.max_paths = 16;
    auto rep = sta::analyze(*design_.top(), *lib_, scfg);
    if (!rep.ok) {
        err_out = rep.errors.empty() ? "STA failed" : rep.errors.front();
        return false;
    }
    last_sta_ = std::move(rep);
    return true;
}

bool TclShell::run_compile(bool ultra, bool gate_clock, std::ostream& os, std::string& err_out) {
    if (!has_design_ || !design_.top()) {
        err_out = "no design elaborated (run analyze + elaborate or read_file first)";
        return false;
    }
    if (!ensure_libraries_loaded(os, err_out)) return false;

    os << "[SYNTH] Running " << (ultra ? "compile_ultra" : "compile")
       << (gate_clock ? " -gate_clock" : "")
       << " on '" << design_.top()->name << "'...\n" << std::flush;

    using Clock = std::chrono::steady_clock;
    auto run_step = [&](const char* label, auto&& pass_obj) -> bool {
        auto t0 = Clock::now();
        auto pr = pass_obj.run(design_);
        double dt = std::chrono::duration<double>(Clock::now() - t0).count();
        const auto* top = design_.top();
        os << "[STAGE] " << label << " (" << std::fixed << std::setprecision(2) << dt << "s): "
           << (top ? top->cells.size() : 0) << " cells, "
           << (top ? top->wires.size() : 0) << " wires, "
           << (top ? top->connections.size() : 0) << " conns\n" << std::flush;
        if (!pr.ok) {
            err_out = pr.errors.empty() ? std::string(label) + " failed" : pr.errors.front();
            return false;
        }
        return true;
    };

    guidance_ = {};
    // Capture lightweight pre-flatten RTL hierarchy snapshot for hierarchical Design View in GUI.
    hier_snapshot_ = gui::capture_hierarchy(design_, lib_.has_value() ? &(*lib_) : nullptr);
    // Stage 1a: Flatten + ProcLower + RTL OptClean (with word-level CSE & Mux resource sharing)
    if (!run_step("flatten", passes::FlattenPass(&guidance_))) return false;
    if (!run_step("proc_lower", passes::ProcLowerPass())) return false;
    {
        passes::OptCleanConfig rcfg;
        rcfg.word_level_share = ultra;
        passes::OptCleanPass oc_rtl(rcfg);
        if (!run_step("opt_clean_rtl", oc_rtl)) return false;
        const auto& rs = oc_rtl.last_stats();
        if (rs.word_cse_merged > 0 || rs.word_mux_shared > 0 || rs.word_mux_collapsed > 0) {
            os << "[OPT] Word-level share: cse=" << rs.word_cse_merged
               << ", mux_shared=" << rs.word_mux_shared
               << ", mux_collapsed=" << rs.word_mux_collapsed << "\n" << std::flush;
        }
    }

    const double eff_clk = constraints_.effective_clock_period(1.0);
    const double eff_unc = constraints_.effective_setup_uncertainty();
    const bool explicit_max_fo = constraints_.max_fanout.has_value();

    // Helper: run Bitblast -> 1-bit OptClean -> ExtractFA -> Techmap -> HFN Buffer.
    auto run_synth_core = [&](const passes::BitblastConfig& bb_cfg,
                              bool high_effort_abc,
                              bool log_opt_stats,
                              const std::unordered_set<std::string>& crit_eps = {}) -> bool {
        if (!run_step("bitblast", passes::BitblastPass(bb_cfg))) return false;
        {
            passes::OptCleanConfig ccfg;
            ccfg.sweep_const_dffs = ultra;
            ccfg.merge_equiv_dffs = ultra;
            passes::OptCleanPass oc1(ccfg, &guidance_);
            if (!run_step("opt_clean_1bit", oc1)) return false;
            if (log_opt_stats) {
                if (oc1.last_stats().const_dffs_removed > 0) {
                    os << "[OPT] Swept " << oc1.last_stats().const_dffs_removed
                       << " constant flip-flop(s) (OPT-1206)\n" << std::flush;
                }
                if (oc1.last_stats().unloaded_dffs_removed > 0) {
                    os << "[OPT] Swept " << oc1.last_stats().unloaded_dffs_removed
                       << " unobservable flip-flop(s) (OPT-1207)\n" << std::flush;
                }
                if (oc1.last_stats().merged_dffs_removed > 0) {
                    os << "[OPT] Merged " << oc1.last_stats().merged_dffs_removed
                       << " equivalent flip-flop(s) (OPT-1215)\n" << std::flush;
                }
            }
        }

        // Only keep pre_opt_snapshot_ for designs where SAT CEC is feasible (< 50k cells).
        if (design_.top()->cells.size() <= 50000) {
            pre_opt_snapshot_ = design_;
        } else {
            pre_opt_snapshot_ = {};
        }

        // Stage 2: Structural Full-Adder / Half-Adder extraction
        if (lib_->find_full_adder().has_value() || lib_->find_half_adder().has_value()) {
            passes::ExtractFaPass efa;
            if (!run_step("extract_fa", efa)) return false;
            const auto& es = efa.last_stats();
            if (es.extracted_fas > 0 || es.extracted_has > 0) {
                if (log_opt_stats) {
                    os << "[FA] Extracted " << es.extracted_fas << " full adders, "
                       << es.extracted_has << " half adders\n" << std::flush;
                }
                if (!run_step("opt_clean_fa", passes::OptCleanPass())) return false;
            }
        }

        // Stage 3: Hybrid ABC (`&dch` + `&nf`) or native timing-driven techmap
        passes::TechmapConfig tcfg;
        tcfg.objective          = passes::TechmapObjective::Area;
        tcfg.run_aig_opt        = high_effort_abc;
        tcfg.map_adders         = true;
        tcfg.infer_clock_gating = gate_clock;
        tcfg.use_abc            = ultra;
        tcfg.target_delay_ns    = std::max(0.1, eff_clk - eff_unc - 0.05);
        tcfg.critical_endpoints = crit_eps;
        passes::TechmapPass tm(*lib_, tcfg, &guidance_);
        if (!run_step("techmap", tm)) return false;
        if (log_opt_stats) {
            const auto& ms = tm.last_stats();
            os << "[MAP] " << (ms.used_abc ? "ABC(&nf) " : "Native ")
               << "AIG: " << ms.aig_ands_before << " -> " << ms.aig_ands_after
               << " ANDs | Mapped " << ms.mapped_comb_cells << " comb ("
               << ms.mapped_fa_cells << " FA, " << ms.mapped_ha_cells << " HA), "
               << ms.mapped_seq_cells << " seq cells";
            if (ms.mapped_icg_cells > 0) os << " (" << ms.mapped_icg_cells << " ICG)";
            if (ms.seq_invs_pushed > 0) os << " [OPT-1208 pushed " << ms.seq_invs_pushed << " INV]";
            if (ms.qn_invs_absorbed > 0) os << " [QN absorbed " << ms.qn_invs_absorbed << " INV]";
            if (ms.abc_crit_pos > 0 || ms.abc_area_pos > 0) {
                os << " [slack-part: " << ms.abc_crit_pos << " crit / " << ms.abc_area_pos << " area POs]";
            }
            os << "\n" << std::flush;
        }

        // Stage 4: Pre-sizing high-fanout buffering.
        passes::HfnBufferConfig hcfg;
        hcfg.max_fanout        = constraints_.max_fanout.value_or(32);
        hcfg.slew_driven       = ultra && !explicit_max_fo;
        hcfg.broadcast_only    = ultra && !explicit_max_fo;
        hcfg.max_transition_ns = constraints_.max_transition_ns.value_or(0.30);
        hcfg.hard_max_fanout   = 256;
        if (ultra && explicit_max_fo) {
            sta::StaConfig hsta;
            hsta.constraints     = constraints_;
            hsta.clock_period_ns = eff_clk;
            hsta.wire_load_model =
                constraints_.wire_load_model.empty() ? "auto" : constraints_.wire_load_model;
            hcfg.sta_cfg         = std::move(hsta);
        }
        passes::HfnBufferPass hfn(*lib_, hcfg);
        if (!run_step("hfn_buffer", hfn)) return false;
        if (log_opt_stats) {
            const auto& hs = hfn.last_stats();
            if (hs.buffers_inserted > 0) {
                os << "[HFN] Buffered " << hs.nets_buffered << " high-fanout nets ("
                   << hs.buffers_inserted << " buffers, max fanout: "
                   << hs.max_fanout_before << " -> " << hs.max_fanout_after << ")\n" << std::flush;
            }
        }
        return true;
    };

    // 2-Pass Slack-Aware Arithmetic Architecture (`compile_ultra` with Liberty FA):
    //   Pass 1 lowers standalone Add/Sub (all widths >= 6), incrementers (w >= 6), and
    //   Mul/CSA final CPAs as compact ripple-carry FA/HA chains and runs fast STA; any tight/
    //   violating arithmetic block is promoted to parallel-prefix (Brent-Kung/Han-Carlson/
    //   Kogge-Stone) in Pass 2 while positive-slack blocks stay compact FA/HA chains.
    bool has_wide_adders = false;
    // Lower threshold to 4 bits (matches bitblast's w >= 4 CSA tree minimum) so narrow
    // multi-operand popcount trees (e.g. 16-bit 5-bit-output popcounts) also enter 2-pass
    // STA and dissolve slow serial FA1 chains when critical.
    constexpr uint32_t kMinTwoPassAdderWidth = 4u;
    if (ultra && lib_->find_full_adder().has_value() && design_.top()) {
        for (const auto& c : design_.top()->cells) {
            if (((c.kind == ir::CellKind::Add || c.kind == ir::CellKind::Sub) &&
                 c.port("Y").width() >= kMinTwoPassAdderWidth) ||
                (c.kind == ir::CellKind::Mul && c.port("Y").width() >= 12)) {
                has_wide_adders = true;
                break;
            }
        }
    }

    if (has_wide_adders) {
        ir::Design pre_bb_design = design_;
        formal::GuidanceLog pre_bb_guidance = guidance_;

        // Probe 3..96-bit adders/CPAs with tagged `Ripple` in Pass 1 so Pass-1 STA promotes
        // critical/violating wide adders (e.g. 34..64-bit MAC/FIR/dot-product CPAs as well as
        // large-SoC 40..89-bit datapaths) to minimum-depth `KoggeStone` in Pass 2, while
        // non-critical adders remain compact `Ripple` / `HanCarlson`.
        constexpr size_t kLargeRtlProbeThreshold = 20000;
        const bool is_large_rtl = (pre_bb_design.top()->cells.size() > kLargeRtlProbeThreshold);
        passes::BitblastConfig bb1;
        bb1.prefer_compact_adders = true;
        bb1.probe_wide_adders     = true;
        if (!run_synth_core(bb1, /*high_effort_abc=*/!is_large_rtl, /*log_opt_stats=*/!is_large_rtl)) {
            return false;
        }

        // Probe STA on Pass 1 to identify ripple adders that need parallel-prefix speed.
        sta::StaConfig psta;
        psta.constraints     = constraints_;
        psta.clock_period_ns = eff_clk;
        psta.wire_load_model =
            constraints_.wire_load_model.empty() ? "auto" : constraints_.wire_load_model;
        auto prep = sta::analyze(*design_.top(), *lib_, psta);

        struct AdderTiming {
            double min_slack = 1e9;
            double min_arr   = 1e9;
            double max_arr   = -1e9;
            uint32_t fa_cnt  = 0;
        };
        std::unordered_map<uint32_t, AdderTiming> adder_stats;
        if (prep.ok) {
            const auto& cells = design_.top()->cells;
            for (size_t cid = 0; cid < cells.size(); ++cid) {
                const uint32_t tag = cells[cid].arith_src_id;
                if (tag == 0) continue;
                auto& st = adder_stats[tag];
                ++st.fa_cnt;
                if (cid < prep.cell_slack.size()) {
                    st.min_slack = std::min(st.min_slack, prep.cell_slack[cid]);
                }
                if (cid < prep.cell_arrival.size()) {
                    st.min_arr = std::min(st.min_arr, prep.cell_arrival[cid]);
                    st.max_arr = std::max(st.max_arr, prep.cell_arrival[cid]);
                }
            }
        }

        // 3-tier slack-aware adder promotion:
        //  - Tier 0 (Ripple): non-critical adders (`min_slack >= 0.15 ns` or tiny carry chain).
        //  - Tier 1 (Sparse prefix: Brent-Kung for W<=10, Han-Carlson for W>10): log2(W)+1 depth
        //    at ~50% fewer prefix gates than Kogge-Stone; used when:
        //      (a) adder is off the worst Pass-1 critical path (`min_slack > prep.min_slack + 0.15*T`),
        //      (b) projected post-sparse slack is moderate (`>= -0.35*T`, since Pass 1 is pre-sizing), or
        //      (c) many narrow-to-medium adders (count >= 6, <= 20 FA stages) sit in a datapath array
        //          (e.g. CORDIC/Viterbi/dot-product) where 12-16 dense Kogge-Stone trees bloat area 2-3x.
        //  - Tier 2 (Dense Kogge-Stone): deeply violating top-critical adders needing strict log2(W) depth.
        constexpr uint32_t kMinRippleStagesToUpgrade = 2;
        constexpr double kRippleUpgradeSlackNs       = 0.15;
        constexpr double kRippleUpgradeDelayFrac     = 0.04;
        // Han-Carlson removes ~70% of O(W) ripple carry delay; Pass-1 STA is also pre-sizing.
        constexpr double kSparseCarryReductionFrac   = 0.70;
        // Moderate pre-sizing deficit (<= 35% of period) closes cleanly with Han-Carlson + timing_opt.
        constexpr double kSparseMaxNegSlackFrac      = 0.35;
        // Adders > 15% of clock period above Pass-1 WNS do not need dense Kogge-Stone.
        constexpr double kOffCritSparseBandFrac      = 0.15;
        // Dense adder arrays (>= 6 adders, <= 20 stages each) use Han-Carlson to avoid 2-3x area bloat.
        constexpr size_t   kAdderArrayMinCount       = 6u;
        constexpr uint32_t kAdderArrayMaxStages      = 20u;
        // Keep tiny narrow adders/popcount CSAs (<= 8 FA stages) in `fast_adder_ids` so their
        // small CSA chains dissolve into ABC (both smaller and faster than rigid FA1 trees).
        constexpr uint32_t kMinSparseStages          = 9u;
        passes::BitblastConfig bb2;
        bb2.prefer_compact_adders = true;
        const bool is_dense_adder_array = (adder_stats.size() >= kAdderArrayMinCount);
        for (const auto& [tag, st] : adder_stats) {
            const double chain_delay = (st.max_arr > st.min_arr) ? (st.max_arr - st.min_arr) : 0.0;
            if (st.fa_cnt >= kMinRippleStagesToUpgrade &&
                st.min_slack < kRippleUpgradeSlackNs &&
                chain_delay > kRippleUpgradeDelayFrac * eff_clk) {
                const double proj_sparse_slack = st.min_slack + kSparseCarryReductionFrac * chain_delay;
                const bool off_wns = (st.min_slack > prep.min_slack_ns + kOffCritSparseBandFrac * eff_clk);
                const bool array_med = is_dense_adder_array && (st.fa_cnt <= kAdderArrayMaxStages);
                if (st.fa_cnt >= kMinSparseStages &&
                    (off_wns || proj_sparse_slack >= -kSparseMaxNegSlackFrac * eff_clk || array_med)) {
                    bb2.med_adder_ids.insert(tag);
                } else {
                    bb2.fast_adder_ids.insert(tag);
                }
            }
        }

        // Collect non-deep-slack Pass-1 endpoints for Slack-Partitioned ABC in Pass 2:
        // any endpoint with pre-sizing slack < +1.0 ns stays protected in `BalancedFast` (`&dch -f`),
        // so ONLY genuinely deep-positive-slack cones (>= +1.0 ns before sizing, >= +1.5 ns after)
        // enter `AreaAggressive` (`resyn2 + resub + &dc2 + &syn2`) with zero risk of turning critical!
        constexpr double kCritEndpointSlackNs = 1.0;
        std::unordered_set<std::string> crit_eps;
        if (prep.ok) {
            for (const auto& [ep_key, sl] : prep.endpoint_slacks) {
                if (sl < kCritEndpointSlackNs) crit_eps.insert(ep_key);
            }
        }

        if (!bb2.fast_adder_ids.empty() || !bb2.med_adder_ids.empty() || is_large_rtl) {
            const size_t total_promoted = bb2.fast_adder_ids.size() + bb2.med_adder_ids.size();
            os << "[ARITH] 2-pass slack-aware adders: promoting " << bb2.fast_adder_ids.size()
               << " Kogge-Stone + " << bb2.med_adder_ids.size() << " sparse-prefix / "
               << adder_stats.size() << " ripple adder(s) (keeping "
               << (adder_stats.size() - total_promoted)
               << " compact FA/HA adders); " << crit_eps.size() << " / "
               << prep.endpoint_slacks.size() << " critical endpoints\n" << std::flush;
            design_   = std::move(pre_bb_design);
            guidance_ = std::move(pre_bb_guidance);
            if (!run_synth_core(bb2, /*high_effort_abc=*/true, /*log_opt_stats=*/true, crit_eps)) {
                return false;
            }
        }
    } else {
        passes::BitblastConfig bb_cfg;
        if (!run_synth_core(bb_cfg, /*high_effort_abc=*/true, /*log_opt_stats=*/true)) {
            return false;
        }
    }

    // Stage 5: SDC-constrained STA-guided gate sizing + interleaved post-sizing slew buffering
    passes::TimingOptConfig topt_cfg;
    topt_cfg.sta_cfg.constraints     = constraints_;
    topt_cfg.sta_cfg.clock_period_ns = constraints_.effective_clock_period(1.0);
    topt_cfg.sta_cfg.wire_load_model =
        constraints_.wire_load_model.empty() ? "auto" : constraints_.wire_load_model;
    topt_cfg.max_iterations          = ultra ? 32 : 16;
    topt_cfg.enable_slew_buffering   = ultra && !explicit_max_fo;
    topt_cfg.max_transition_ns       = constraints_.max_transition_ns.value_or(0.30);
    passes::TimingOptPass topt(*lib_, topt_cfg);
    if (!run_step("timing_opt", topt)) return false;
    const auto& ts = topt.last_stats();
    if (ts.upsized_cells > 0 || ts.downsized_cells > 0 ||
        ts.pin_swaps > 0 || ts.cloned_cells > 0 ||
        ts.slew_buffers_inserted > 0 || ts.buffers_removed > 0 ||
        ts.remapped_cells > 0) {
        os << "[TIMING] Opt: upsized=" << ts.upsized_cells
           << ", downsized=" << ts.downsized_cells
           << ", pin_swaps=" << ts.pin_swaps
           << ", cloned=" << ts.cloned_cells;
        if (ts.slew_buffers_inserted > 0) {
            os << ", slew_bufs=" << ts.slew_buffers_inserted;
        }
        if (ts.buffers_removed > 0) {
            os << ", bufs_removed=" << ts.buffers_removed;
        }
        if (ts.remapped_cells > 0) {
            os << ", remapped=" << ts.remapped_cells;
        }
        os << ", arrival: " << ts.arrival_before_ns << " -> " << ts.arrival_after_ns
           << " ns, slack: " << ts.slack_before_ns << " -> " << ts.slack_after_ns
           << " ns, area: " << ts.area_before << " -> " << ts.area_after << " um^2\n";
    }

    is_compiled_ = true;
    last_sta_.reset();
    if (!ensure_sta_report(err_out)) return false;

    if (!svf_path_.empty()) {
        std::ofstream svf_ofs(svf_path_);
        if (svf_ofs) {
            formal::FormalityOptions fopts;
            fopts.rtl_files  = rtl_files_;
            fopts.top_module = design_.top()->name;
            fopts.svf_path   = svf_path_;
            formal::write_svf(svf_ofs, guidance_, design_, fopts);
            os << "[SVF] Wrote Formality guidance to " << svf_path_ << "\n";
            std::ostringstream cuts_ss;
            const size_t ncuts = formal::write_cutpoints_tcl(cuts_ss, design_, fopts);
            if (ncuts > 0) {
                std::ofstream cofs(svf_path_ + ".cuts.tcl");
                if (cofs) {
                    cofs << cuts_ss.str();
                    os << "[SVF] Wrote " << ncuts << " arithmetic cutpoints to "
                       << svf_path_ << ".cuts.tcl\n";
                }
            }
        }
    }
    return true;
}

int TclShell::dispatch_command(const std::string& cmd,
                               const std::vector<std::string>& raw_args,
                               std::string& tcl_res) {
    // Handle Synopsys-style trailing output redirection: `cmd ... > file` or `>> file`.
    std::vector<std::string> args = raw_args;
    std::string redir_file;
    bool redir_append = false;
    if (args.size() >= 3 &&
        (args[args.size() - 2] == ">" || args[args.size() - 2] == ">>")) {
        redir_append = (args[args.size() - 2] == ">>");
        redir_file   = args.back();
        args.resize(args.size() - 2);
    }

    std::ostringstream local_out;
    std::ostream& os = redir_file.empty() ? (*out_) : static_cast<std::ostream&>(local_out);

    auto flush_redir = [&]() -> bool {
        if (redir_file.empty()) return true;
        std::ofstream ofs(redir_file, redir_append ? (std::ios::out | std::ios::app)
                                                   : (std::ios::out | std::ios::trunc));
        if (!ofs) {
            tcl_res = "cannot open redirect output file: " + redir_file;
            return false;
        }
        ofs << local_out.str();
        return true;
    };

    auto fail = [&](const std::string& msg) -> int {
        tcl_res = cmd + ": " + msg;
        return TCL_ERROR;
    };

    // --- Lifecycle ---
    if (cmd == "exit" || cmd == "quit") {
        exit_requested_ = true;
        tcl_res = kExitSentinel;
        return TCL_ERROR;
    }

    // --- Variables & Environment ---
    if (cmd == "set_app_var") {
        if (args.size() < 3) return fail("usage: set_app_var <var> <value>");
        app_vars_[args[1]] = args[2];
        Tcl_SetVar(interp_, args[1].c_str(), args[2].c_str(), TCL_GLOBAL_ONLY);
        tcl_res = args[2];
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "get_app_var") {
        if (args.size() < 2) return fail("usage: get_app_var <var>");
        if (auto it = app_vars_.find(args[1]); it != app_vars_.end()) {
            tcl_res = it->second;
        } else if (const char* v = Tcl_GetVar(interp_, args[1].c_str(), TCL_GLOBAL_ONLY)) {
            tcl_res = v;
        }
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "set_host_options" || cmd == "define_design_lib" ||
        cmd == "suppress_message" || cmd == "uniquify" ||
        cmd == "set_fix_multiple_port_nets" || cmd == "set_units") {
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "set_svf") {
        if (args.size() >= 2 && args[1] == "-off") {
            svf_path_.clear();
        } else if (args.size() >= 2) {
            svf_path_ = args.back();
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "redirect") {
        bool app = false;
        size_t idx = 1;
        while (idx < args.size() && !args[idx].empty() && args[idx][0] == '-') {
            if (args[idx] == "-append") app = true;
            ++idx;
        }
        if (idx + 1 >= args.size()) return fail("usage: redirect [-append] <file> <script>");
        std::string fname  = args[idx];
        std::string script = args[idx + 1];
        std::ostringstream cap;
        std::ostream* prev_out = out_;
        out_ = &cap;
        int rc = Tcl_Eval(interp_, script.c_str());
        out_ = prev_out;
        std::ofstream ofs(fname, app ? (std::ios::out | std::ios::app)
                                     : (std::ios::out | std::ios::trunc));
        if (!ofs) return fail("cannot open file: " + fname);
        ofs << cap.str();
        tcl_res = Tcl_GetStringResult(interp_);
        return rc;
    }

    // --- Library & Design Loading ---
    if (cmd == "read_liberty") {
        if (args.size() < 2) return fail("usage: read_liberty <file.lib ...>");
        for (size_t i = 1; i < args.size(); ++i) {
            std::string path = resolve_file_path(args[i]);
            std::string lerr;
            auto parsed = tech::LibertyLibrary::parse_file(path, &lerr);
            if (!parsed) return fail(lerr);
            if (!lib_.has_value()) {
                os << "[LIB] Loaded Liberty '" << parsed->name << "' ("
                   << parsed->cells.size() << " cells)\n";
                lib_ = std::move(*parsed);
            } else {
                uint32_t added = lib_->merge_from(std::move(*parsed));
                os << "[LIB] Merged +" << added << " cells from '" << path << "'\n";
            }
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "analyze") {
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-define" && i + 1 < args.size()) {
                for (const auto& def : split_tcl_list(args[++i])) {
                    if (!def.empty()) rtl_defines_.push_back(def);
                }
            } else if (args[i] == "-format" || args[i] == "-library" || args[i] == "-lib" ||
                       args[i] == "-work") {
                ++i; // skip flag argument
            } else if (!args[i].empty() && args[i][0] == '-') {
                continue;
            } else {
                std::string direct = resolve_file_path(args[i]);
                if (fs::exists(direct)) {
                    rtl_files_.push_back(direct);
                } else {
                    for (const auto& f : split_tcl_list(args[i])) {
                        rtl_files_.push_back(resolve_file_path(f));
                    }
                }
            }
        }
        if (rtl_files_.size() <= 5) {
            os << "[RTL] Analyzed " << rtl_files_.size() << " source file(s)\n";
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "elaborate") {
        std::string top;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-library" || args[i] == "-lib" ||
                args[i] == "-architecture" || args[i] == "-parameters") {
                ++i;
            } else if (!args[i].empty() && args[i][0] == '-') {
                continue;
            } else {
                top = args[i];
            }
        }
        if (rtl_files_.empty()) return fail("no RTL files analyzed (run analyze first)");
        frontend::SlangFrontend fe;
        frontend::FrontendOptions fopts;
        fopts.files        = rtl_files_;
        fopts.top_module   = top;
        fopts.include_dirs = include_dirs_;
        fopts.defines      = rtl_defines_;
        if (const char* sp = Tcl_GetVar(interp_, "search_path", TCL_GLOBAL_ONLY); sp && sp[0]) {
            for (const auto& dir : split_tcl_list(sp)) {
                if (fs::is_directory(dir)) fopts.include_dirs.push_back(dir);
            }
        }
        auto fres = fe.load(fopts);
        for (const auto& w : fres.warnings) {
            if (err_) *err_ << "Warning: " << w << "\n";
        }
        if (!fres.ok) {
            return fail(fres.errors.empty() ? "elaboration failed" : fres.errors.front());
        }
        design_     = std::move(fres.design);
        has_design_ = (design_.top() != nullptr);
        top_module_ = has_design_ ? design_.top()->name : top;
        is_compiled_ = false;
        hier_snapshot_.reset();
        last_sta_.reset();
        os << "[RTL] Elaborated top module '" << top_module_ << "' ("
           << design_.modules.size() << " module(s))\n";
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "read_file" || cmd == "read_verilog" || cmd == "read_sverilog") {
        std::vector<std::string> files;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-format" || args[i] == "-define") {
                ++i;
            } else if (!args[i].empty() && args[i][0] == '-') {
                continue;
            } else {
                std::string direct = resolve_file_path(args[i]);
                if (fs::exists(direct)) {
                    files.push_back(direct);
                } else {
                    for (const auto& f : split_tcl_list(args[i])) {
                        files.push_back(resolve_file_path(f));
                    }
                }
            }
        }
        if (files.empty()) return fail("no input files specified");
        rtl_files_.insert(rtl_files_.end(), files.begin(), files.end());
        frontend::SlangFrontend fe;
        frontend::FrontendOptions fopts;
        fopts.files        = rtl_files_;
        fopts.top_module   = top_module_;
        fopts.include_dirs = include_dirs_;
        fopts.defines      = rtl_defines_;
        if (const char* sp = Tcl_GetVar(interp_, "search_path", TCL_GLOBAL_ONLY); sp && sp[0]) {
            for (const auto& dir : split_tcl_list(sp)) {
                if (fs::is_directory(dir)) fopts.include_dirs.push_back(dir);
            }
        }
        auto fres = fe.load(fopts);
        if (!fres.ok) {
            return fail(fres.errors.empty() ? "read failed" : fres.errors.front());
        }
        design_      = std::move(fres.design);
        has_design_  = (design_.top() != nullptr);
        top_module_  = has_design_ ? design_.top()->name : "";
        is_compiled_ = false;
        hier_snapshot_.reset();
        last_sta_.reset();
        os << "[RTL] Loaded design '" << top_module_ << "' from " << files.size() << " file(s)\n";
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "current_design") {
        if (args.size() >= 2) {
            top_module_ = args[1];
            if (has_design_) {
                if (auto* m = design_.find_module(top_module_)) {
                    design_.top_module = m->id;
                }
            }
        }
        tcl_res = (has_design_ && design_.top()) ? design_.top()->name : top_module_;
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "link") {
        std::string err_msg;
        if (!ensure_libraries_loaded(os, err_msg)) return fail(err_msg);
        if (!has_design_ || !design_.top()) return fail("no current design to link");
        os << "Linking design '" << design_.top()->name << "' against library '"
           << lib_->name << "' (" << lib_->cells.size() << " cells).\n";
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "check_design") {
        if (!has_design_ || !design_.top()) return fail("no current design");
        auto vr = ir::verify(design_);
        os << "****************************************\n"
           << "Report : check_design\n"
           << "Design : " << design_.top()->name << "\n"
           << "****************************************\n";
        if (vr.ok) {
            os << "No errors found (" << design_.modules.size() << " module(s), "
               << design_.top()->cells.size() << " cell(s), "
               << design_.top()->wires.size() << " wire(s)).\n";
            tcl_res = "1";
        } else {
            for (const auto& e : vr.errors) os << "Error: " << e << "\n";
            tcl_res = "0";
        }
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    // --- Collections ---
    if (cmd == "get_ports") {
        std::vector<std::string> pats;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] == '-') continue;
            for (const auto& p : expand_arg_items(args[i])) pats.push_back(p);
        }
        if (pats.empty()) pats.push_back("*");
        std::vector<std::string> matched;
        if (has_design_ && design_.top()) {
            for (const auto& w : design_.top()->wires) {
                if (!w.is_port()) continue;
                for (const auto& pat : pats) {
                    if (sta::sdc_glob_match(pat, w.name)) {
                        matched.push_back(w.name);
                        break;
                    }
                }
            }
        } else {
            matched = pats;
        }
        tcl_res = make_collection(Collection::Kind::Port, std::move(matched));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "all_inputs") {
        std::vector<std::string> items;
        if (has_design_ && design_.top()) {
            for (const auto& w : design_.top()->wires) {
                if (w.port_dir == ir::PortDir::Input || w.port_dir == ir::PortDir::InOut) {
                    items.push_back(w.name);
                }
            }
        }
        tcl_res = make_collection(Collection::Kind::Port, std::move(items));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "all_outputs") {
        std::vector<std::string> items;
        if (has_design_ && design_.top()) {
            for (const auto& w : design_.top()->wires) {
                if (w.port_dir == ir::PortDir::Output || w.port_dir == ir::PortDir::InOut) {
                    items.push_back(w.name);
                }
            }
        }
        tcl_res = make_collection(Collection::Kind::Port, std::move(items));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "get_clocks" || cmd == "all_clocks") {
        std::vector<std::string> pats;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] == '-') continue;
            for (const auto& p : expand_arg_items(args[i])) pats.push_back(p);
        }
        if (pats.empty()) pats.push_back("*");
        std::vector<std::string> matched;
        for (const auto& c : constraints_.clocks) {
            for (const auto& pat : pats) {
                if (sta::sdc_glob_match(pat, c.name)) {
                    matched.push_back(c.name);
                    break;
                }
            }
        }
        tcl_res = make_collection(Collection::Kind::Clock, std::move(matched));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "get_cells" || cmd == "all_registers") {
        std::vector<std::string> pats;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] == '-') continue;
            for (const auto& p : expand_arg_items(args[i])) pats.push_back(p);
        }
        if (pats.empty()) pats.push_back("*");
        std::vector<std::string> matched;
        if (has_design_ && design_.top()) {
            for (const auto& c : design_.top()->cells) {
                bool is_seq = (c.kind == ir::CellKind::GDff || c.kind == ir::CellKind::GSdff ||
                               c.kind == ir::CellKind::GAdff || c.kind == ir::CellKind::Dff ||
                               c.kind == ir::CellKind::Adff);
                if (c.kind == ir::CellKind::TargetCell && lib_.has_value()) {
                    if (const auto* lc = lib_->find_cell(c.type_name)) is_seq = lc->is_sequential;
                }
                if (cmd == "all_registers" && !is_seq) continue;
                for (const auto& pat : pats) {
                    if (sta::sdc_glob_match(pat, c.name)) {
                        matched.push_back(c.name);
                        break;
                    }
                }
            }
        }
        tcl_res = make_collection(Collection::Kind::Cell, std::move(matched));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "get_lib_cells") {
        std::vector<std::string> pats;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] == '-') continue;
            for (const auto& p : expand_arg_items(args[i])) pats.push_back(strip_lib_prefix(p));
        }
        if (pats.empty()) pats.push_back("*");
        std::vector<std::string> matched;
        if (lib_.has_value()) {
            for (const auto& c : lib_->cells) {
                for (const auto& pat : pats) {
                    if (sta::sdc_glob_match(pat, c.name)) {
                        matched.push_back(c.name);
                        break;
                    }
                }
            }
        } else {
            matched = pats; // keep glob patterns until library loads
        }
        tcl_res = make_collection(Collection::Kind::LibCell, std::move(matched));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "get_nets") {
        std::vector<std::string> pats;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] == '-') continue;
            for (const auto& p : expand_arg_items(args[i])) pats.push_back(p);
        }
        if (pats.empty()) pats.push_back("*");
        std::vector<std::string> matched;
        if (has_design_ && design_.top()) {
            for (const auto& w : design_.top()->wires) {
                for (const auto& pat : pats) {
                    if (sta::sdc_glob_match(pat, w.name)) {
                        matched.push_back(w.name);
                        break;
                    }
                }
            }
        }
        tcl_res = make_collection(Collection::Kind::Net, std::move(matched));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "remove_from_collection") {
        if (args.size() < 3) return fail("usage: remove_from_collection <col1> <col2>");
        auto base = expand_arg_items(args[1]);
        auto rem  = expand_arg_items(args[2]);
        std::unordered_set<std::string> rem_set(rem.begin(), rem.end());
        std::vector<std::string> kept;
        for (const auto& item : base) {
            if (!rem_set.contains(item)) kept.push_back(item);
        }
        tcl_res = make_collection(Collection::Kind::Generic, std::move(kept));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "add_to_collection") {
        if (args.size() < 3) return fail("usage: add_to_collection <col1> <col2>");
        auto items = expand_arg_items(args[1]);
        std::unordered_set<std::string> seen(items.begin(), items.end());
        for (const auto& item : expand_arg_items(args[2])) {
            if (seen.insert(item).second) items.push_back(item);
        }
        tcl_res = make_collection(Collection::Kind::Generic, std::move(items));
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "sizeof_collection") {
        if (args.size() < 2) {
            tcl_res = "0";
        } else {
            tcl_res = std::to_string(expand_arg_items(args[1]).size());
        }
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "load_of") {
        if (args.size() < 2) return fail("usage: load_of <lib/cell/pin>");
        std::string err_msg;
        double cap = 0.003;
        if (ensure_libraries_loaded(os, err_msg) && lib_.has_value()) {
            // Format: [lib/]cell/pin
            std::string spec = args[1];
            auto slash2 = spec.rfind('/');
            if (slash2 != std::string::npos) {
                std::string pin_name = spec.substr(slash2 + 1);
                std::string rest     = spec.substr(0, slash2);
                auto slash1          = rest.rfind('/');
                std::string cell_name =
                    (slash1 != std::string::npos) ? rest.substr(slash1 + 1) : rest;
                if (const auto* lc = lib_->find_cell(cell_name)) {
                    if (const auto* lp = lc->find_pin(pin_name); lp && lp->capacitance > 0.0) {
                        cap = lp->capacitance;
                    }
                }
            }
        }
        std::ostringstream coss;
        coss << std::fixed << std::setprecision(6) << cap;
        tcl_res = coss.str();
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "get_object_name") {
        if (args.size() < 2) return fail("usage: get_object_name <collection>");
        auto items = expand_arg_items(args[1]);
        std::ostringstream oss;
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) oss << " ";
            oss << items[i];
        }
        tcl_res = oss.str();
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    // --- SDC Constraints ---
    if (cmd == "create_clock") {
        sta::ClockDef clk;
        bool has_period = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-name" && i + 1 < args.size()) {
                clk.name = args[++i];
            } else if (args[i] == "-period" && i + 1 < args.size()) {
                if (!parse_double(args[++i], clk.period_ns)) return fail("invalid -period value");
                has_period = true;
            } else if (args[i] == "-waveform" && i + 1 < args.size()) {
                ++i; // accept waveform list
            } else if (args[i] == "-add") {
                continue;
            } else if (!args[i].empty() && args[i][0] == '-') {
                continue;
            } else {
                for (const auto& p : expand_arg_items(args[i])) clk.port_names.push_back(p);
            }
        }
        if (!has_period) return fail("missing -period");
        if (clk.name.empty()) {
            clk.name = clk.port_names.empty() ? "clk" : clk.port_names.front();
        }
        if (auto* existing = constraints_.find_clock(clk.name)) {
            *existing = std::move(clk);
        } else {
            constraints_.clocks.push_back(std::move(clk));
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_clock_uncertainty") {
        bool is_setup = false;
        bool is_hold  = false;
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> targets;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-setup") is_setup = true;
            else if (args[i] == "-hold") is_hold = true;
            else if (args[i] == "-from" || args[i] == "-to") {
                if (i + 1 < args.size()) ++i;
            } else if (!args[i].empty() && args[i][0] == '-' && !has_val && !parse_double(args[i], val)) {
                continue;
            } else if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else {
                for (const auto& t : expand_arg_items(args[i])) targets.push_back(t);
            }
        }
        if (!has_val) return fail("missing uncertainty value");
        if (!is_setup && !is_hold) { is_setup = true; is_hold = true; }
        for (auto& c : constraints_.clocks) {
            bool match = targets.empty();
            for (const auto& t : targets) {
                if (sta::sdc_glob_match(t, c.name)) { match = true; break; }
            }
            if (match) {
                if (is_setup) c.uncertainty_setup_ns = val;
                if (is_hold)  c.uncertainty_hold_ns  = val;
            }
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_clock_transition") {
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> targets;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-rise" || args[i] == "-fall" || args[i] == "-max" || args[i] == "-min") {
                continue;
            } else if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else {
                for (const auto& t : expand_arg_items(args[i])) targets.push_back(t);
            }
        }
        if (!has_val) return fail("missing transition value");
        for (auto& c : constraints_.clocks) {
            bool match = targets.empty();
            for (const auto& t : targets) {
                if (sta::sdc_glob_match(t, c.name)) { match = true; break; }
            }
            if (match) c.transition_ns = val;
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_input_delay" || cmd == "set_output_delay") {
        const bool is_in = (cmd == "set_input_delay");
        std::string clk_name;
        bool is_max = false, is_min = false;
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> port_list;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-clock" && i + 1 < args.size()) {
                clk_name = args[++i];
            } else if (args[i] == "-max") {
                is_max = true;
            } else if (args[i] == "-min") {
                is_min = true;
            } else if (args[i] == "-rise" || args[i] == "-fall" || args[i] == "-add_delay" ||
                       args[i] == "-clock_fall" || args[i] == "-network_latency_included" ||
                       args[i] == "-source_latency_included") {
                continue;
            } else if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else {
                for (const auto& p : expand_arg_items(args[i])) port_list.push_back(p);
            }
        }
        if (!has_val) return fail("missing delay value");
        if (!is_max && !is_min) { is_max = true; is_min = true; }
        for (const auto& p : port_list) {
            auto& pc = constraints_.ports[p];
            if (!clk_name.empty()) pc.clock_name = clk_name;
            if (is_in) {
                if (is_max) pc.input_delay_max_ns = val;
                if (is_min) pc.input_delay_min_ns = val;
            } else {
                if (is_max) pc.output_delay_max_ns = val;
                if (is_min) pc.output_delay_min_ns = val;
            }
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_input_transition") {
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> port_list;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-rise" || args[i] == "-fall" || args[i] == "-max" || args[i] == "-min") {
                continue;
            } else if (args[i] == "-clock" && i + 1 < args.size()) {
                ++i;
            } else if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else {
                for (const auto& p : expand_arg_items(args[i])) port_list.push_back(p);
            }
        }
        if (!has_val) return fail("missing transition value");
        for (const auto& p : port_list) {
            constraints_.ports[p].input_transition_ns = val;
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_load") {
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> port_list;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-pin_load" || args[i] == "-wire_load" ||
                args[i] == "-max" || args[i] == "-min") {
                continue;
            } else if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else {
                for (const auto& p : expand_arg_items(args[i])) port_list.push_back(p);
            }
        }
        if (!has_val) return fail("missing capacitance value");
        const double load_pf = lib_.has_value() ? (val * lib_->cap_scale_to_pf) : val;
        for (const auto& p : port_list) {
            constraints_.ports[p].load_pf = load_pf;
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_wire_load_model") {
        std::string wname;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-name" && i + 1 < args.size()) {
                wname = args[++i];
            } else if ((args[i] == "-library" || args[i] == "-lib") && i + 1 < args.size()) {
                ++i;
            } else if (args[i] == "-min" || args[i] == "-max") {
                continue;
            } else if (wname.empty() && !args[i].empty() && args[i][0] != '-') {
                wname = args[i];
            }
        }
        if (wname.empty()) return fail("usage: set_wire_load_model -name <model_name>");
        constraints_.wire_load_model = wname;
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_wire_load_mode") {
        if (args.size() < 2) return fail("usage: set_wire_load_mode <top|enclosed|segmented>");
        constraints_.wire_load_mode = args[1];
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_wire_load_selection_group") {
        if (args.size() < 2) return fail("usage: set_wire_load_selection_group <name>");
        constraints_.wire_load_selection_group = args[1];
        if (constraints_.wire_load_model.empty()) constraints_.wire_load_model = "auto";
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_driving_cell") {
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "create_generated_clock") {
        sta::ClockDef gc;
        gc.is_generated = true;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-name" && i + 1 < args.size()) {
                gc.name = args[++i];
            } else if (args[i] == "-master_clock" && i + 1 < args.size()) {
                gc.master_clock = args[++i];
            } else if (args[i] == "-source" && i + 1 < args.size()) {
                auto items = expand_arg_items(args[++i]);
                if (!items.empty()) gc.source_pin = items.front();
            } else if (args[i] == "-divide_by" && i + 1 < args.size()) {
                int v = 1;
                if (parse_int(args[++i], v) && v >= 1) gc.divide_by = v;
            } else if (args[i] == "-multiply_by" && i + 1 < args.size()) {
                int v = 1;
                if (parse_int(args[++i], v) && v >= 1) gc.multiply_by = v;
            } else if (args[i] == "-add" || args[i] == "-invert") {
                continue;
            } else if (!args[i].empty() && args[i][0] != '-') {
                for (const auto& p : expand_arg_items(args[i])) gc.port_names.push_back(p);
            }
        }
        if (gc.name.empty() && !gc.port_names.empty()) gc.name = gc.port_names.front();
        if (gc.name.empty()) return fail("usage: create_generated_clock -name <clk> -source <pin> [-divide_by N] <target>");
        // Derive period from master clock (by name, source port, or primary clock).
        const sta::ClockDef* master = nullptr;
        if (!gc.master_clock.empty()) master = constraints_.find_clock(gc.master_clock);
        if (!master && !gc.source_pin.empty()) {
            for (const auto& c : constraints_.clocks) {
                for (const auto& pn : c.port_names) {
                    if (pn == gc.source_pin) { master = &c; break; }
                }
                if (master) break;
            }
        }
        if (!master && !constraints_.clocks.empty()) master = &constraints_.clocks.front();
        double base_per = master ? master->period_ns : 1.0;
        if (master && gc.master_clock.empty()) gc.master_clock = master->name;
        gc.period_ns = base_per * static_cast<double>(gc.divide_by) / static_cast<double>(gc.multiply_by);
        if (auto* existing = constraints_.find_clock(gc.name)) {
            *existing = gc;
        } else {
            constraints_.clocks.push_back(gc);
        }
        os << "[SDC] create_generated_clock '" << gc.name << "' period=" << gc.period_ns
           << " ns (master=" << (gc.master_clock.empty() ? "default" : gc.master_clock)
           << ", div=" << gc.divide_by << ", mul=" << gc.multiply_by << ")\n";
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_clock_groups") {
        sta::ClockGroupDef cg;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-asynchronous") {
                cg.kind = sta::ClockGroupDef::Kind::Asynchronous;
            } else if (args[i] == "-logically_exclusive") {
                cg.kind = sta::ClockGroupDef::Kind::LogicallyExclusive;
            } else if (args[i] == "-physically_exclusive") {
                cg.kind = sta::ClockGroupDef::Kind::PhysicallyExclusive;
            } else if (args[i] == "-group" && i + 1 < args.size()) {
                auto items = expand_arg_items(args[++i]);
                if (!items.empty()) cg.groups.push_back(std::move(items));
            }
        }
        if (cg.groups.size() >= 2) {
            constraints_.clock_groups.push_back(std::move(cg));
            last_sta_.reset();
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_clock_latency") {
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> target_clks;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-source" || args[i] == "-max" || args[i] == "-min" ||
                args[i] == "-rise" || args[i] == "-fall" || args[i] == "-early" || args[i] == "-late") {
                continue;
            } else if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else if (!args[i].empty() && args[i][0] != '-') {
                for (const auto& s : expand_arg_items(args[i])) target_clks.push_back(s);
            }
        }
        if (!has_val) return fail("usage: set_clock_latency <ns> [clocks]");
        if (target_clks.empty()) {
            for (auto& c : constraints_.clocks) c.latency_ns = val;
        } else {
            for (const auto& nm : target_clks) {
                for (auto& c : constraints_.clocks) {
                    if (sta::sdc_glob_match(nm, c.name)) c.latency_ns = val;
                }
            }
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_case_analysis") {
        if (args.size() < 3) return fail("usage: set_case_analysis <0|1|rising|falling> <ports_or_pins>");
        uint8_t val = 0;
        if (args[1] == "1" || args[1] == "one" || args[1] == "high" || args[1] == "rising") val = 1;
        else if (args[1] == "0" || args[1] == "zero" || args[1] == "low" || args[1] == "falling") val = 0;
        else return fail("set_case_analysis: expected 0 or 1");
        uint32_t cnt = 0;
        for (size_t i = 2; i < args.size(); ++i) {
            for (const auto& s : expand_arg_items(args[i])) {
                constraints_.case_analysis[s] = val;
                ++cnt;
            }
        }
        os << "[SDC] set_case_analysis " << static_cast<int>(val) << " on " << cnt << " target(s)\n";
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_disable_timing") {
        std::string from_pin, to_pin;
        std::vector<std::string> targets;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-from" && i + 1 < args.size()) from_pin = args[++i];
            else if (args[i] == "-to" && i + 1 < args.size()) to_pin = args[++i];
            else if (!args[i].empty() && args[i][0] != '-') {
                for (const auto& s : expand_arg_items(args[i])) targets.push_back(s);
            }
        }
        if (targets.empty()) return fail("usage: set_disable_timing <cells> [-from pin] [-to pin]");
        for (const auto& t : targets) {
            constraints_.disable_timings.push_back({t, from_pin, to_pin});
        }
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_min_delay") {
        sta::TimingException ex;
        ex.kind = sta::TimingException::Kind::MinDelay;
        bool has_val = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-from" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.from_patterns.push_back(s);
            } else if (args[i] == "-to" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.to_patterns.push_back(s);
            } else if (!has_val && parse_double(args[i], ex.delay_ns)) {
                has_val = true;
            }
        }
        if (!has_val) return fail("missing min_delay value");
        constraints_.exceptions.push_back(std::move(ex));
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_switching_activity") {
        double sp = 0.5;
        double tr = constraints_.default_toggle_rate;
        std::vector<std::string> targets;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-static_probability" && i + 1 < args.size()) {
                parse_double(args[++i], sp);
            } else if (args[i] == "-toggle_rate" && i + 1 < args.size()) {
                parse_double(args[++i], tr);
            } else if (args[i] == "-period" && i + 1 < args.size()) {
                ++i;
            } else if (!args[i].empty() && args[i][0] != '-') {
                for (const auto& s : expand_arg_items(args[i])) targets.push_back(s);
            }
        }
        if (targets.empty()) {
            constraints_.default_toggle_rate = std::max(0.0, tr);
        } else {
            for (const auto& t : targets) {
                constraints_.switching_activity[t] = {sp, std::max(0.0, tr)};
            }
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_max_time_borrow") {
        double val = 0.0;
        bool has_val = false;
        std::vector<std::string> targets;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!has_val && parse_double(args[i], val)) {
                has_val = true;
            } else if (!args[i].empty() && args[i][0] != '-') {
                for (const auto& s : expand_arg_items(args[i])) targets.push_back(s);
            }
        }
        if (!has_val || val < 0.0) return fail("usage: set_max_time_borrow <ns> [cells|design]");
        bool global_target = targets.empty();
        for (const auto& t : targets) {
            if (has_design_ && design_.top() && t == design_.top()->name) {
                global_target = true;
            } else {
                constraints_.cell_max_time_borrow_ns[t] = val;
            }
        }
        if (global_target) constraints_.max_time_borrow_ns = val;
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_max_fanout") {
        double v = 0.0;
        if (args.size() < 2 || !parse_double(args[1], v) || v < 1.0) {
            return fail("usage: set_max_fanout <N> [design]");
        }
        constraints_.max_fanout = static_cast<uint32_t>(v);
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "set_max_transition") {
        double v = 0.0;
        if (args.size() < 2 || !parse_double(args[1], v)) {
            return fail("usage: set_max_transition <ns> [design]");
        }
        constraints_.max_transition_ns = v;
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "set_max_capacitance") {
        double v = 0.0;
        if (args.size() < 2 || !parse_double(args[1], v)) {
            return fail("usage: set_max_capacitance <pF> [design]");
        }
        constraints_.max_capacitance_pf = v;
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "set_max_area") {
        double v = 0.0;
        if (args.size() < 2 || !parse_double(args[1], v)) {
            return fail("usage: set_max_area <area>");
        }
        constraints_.max_area = v;
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_dont_use") {
        uint32_t total = 0;
        for (size_t i = 1; i < args.size(); ++i) {
            for (const auto& item : expand_arg_items(args[i])) {
                std::string pat = strip_lib_prefix(item);
                constraints_.dont_use_patterns.push_back(pat);
                if (lib_.has_value()) total += lib_->apply_dont_use(pat);
            }
        }
        if (total > 0) os << "[LIB] set_dont_use excluded " << total << " cell(s)\n";
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_false_path") {
        sta::TimingException ex;
        ex.kind = sta::TimingException::Kind::FalsePath;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-from" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.from_patterns.push_back(s);
            } else if (args[i] == "-to" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.to_patterns.push_back(s);
            } else if (args[i] == "-through" && i + 1 < args.size()) {
                ++i;
            }
        }
        constraints_.exceptions.push_back(std::move(ex));
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_multicycle_path") {
        sta::TimingException ex;
        ex.kind = sta::TimingException::Kind::MulticycleSetup;
        bool has_mult = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-setup") {
                ex.kind = sta::TimingException::Kind::MulticycleSetup;
            } else if (args[i] == "-hold") {
                ex.kind = sta::TimingException::Kind::MulticycleHold;
            } else if (args[i] == "-from" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.from_patterns.push_back(s);
            } else if (args[i] == "-to" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.to_patterns.push_back(s);
            } else if (args[i] == "-start" || args[i] == "-end") {
                continue;
            } else if (!has_mult && parse_int(args[i], ex.multiplier)) {
                has_mult = true;
            }
        }
        if (!has_mult) return fail("missing cycle multiplier");
        constraints_.exceptions.push_back(std::move(ex));
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "set_max_delay") {
        sta::TimingException ex;
        ex.kind = sta::TimingException::Kind::MaxDelay;
        bool has_val = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-from" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.from_patterns.push_back(s);
            } else if (args[i] == "-to" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) ex.to_patterns.push_back(s);
            } else if (!has_val && parse_double(args[i], ex.delay_ns)) {
                has_val = true;
            }
        }
        if (!has_val) return fail("missing max_delay value");
        constraints_.exceptions.push_back(std::move(ex));
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "group_path") {
        sta::PathGroupDef pg;
        bool is_default = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-name" && i + 1 < args.size()) {
                pg.name = args[++i];
            } else if (args[i] == "-from" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) pg.from_patterns.push_back(s);
            } else if (args[i] == "-to" && i + 1 < args.size()) {
                for (const auto& s : expand_arg_items(args[++i])) pg.to_patterns.push_back(s);
            } else if (args[i] == "-through" && i + 1 < args.size()) {
                ++i;
            } else if (args[i] == "-weight" && i + 1 < args.size()) {
                double w = 1.0;
                if (!parse_double(args[++i], w) || w <= 0.0) {
                    return fail("group_path: -weight must be a positive number");
                }
                pg.weight = w;
            } else if (args[i] == "-critical_range" && i + 1 < args.size()) {
                double cr = 0.0;
                if (!parse_double(args[++i], cr) || cr < 0.0) {
                    return fail("group_path: -critical_range must be non-negative");
                }
                pg.critical_range_ns = cr;
            } else if (args[i] == "-default") {
                is_default = true;
            }
        }
        if (is_default) {
            if (!pg.name.empty()) {
                constraints_.path_groups.erase(
                    std::remove_if(constraints_.path_groups.begin(), constraints_.path_groups.end(),
                                   [&](const sta::PathGroupDef& d) { return d.name == pg.name; }),
                    constraints_.path_groups.end());
            } else {
                constraints_.path_groups.clear();
            }
            last_sta_.reset();
            tcl_res = "1";
            return flush_redir() ? TCL_OK : TCL_ERROR;
        }
        if (pg.name.empty()) return fail("usage: group_path -name <group> [-from ...] [-to ...] [-weight W] [-critical_range R]");
        os << "[SDC] group_path '" << pg.name << "' (weight=" << pg.weight;
        if (pg.critical_range_ns > 0.0) os << ", critical_range=" << pg.critical_range_ns << " ns";
        os << ")\n";
        constraints_.path_groups.push_back(std::move(pg));
        last_sta_.reset();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "source") {
        if (args.size() < 2) return fail("usage: source <file>");
        auto r = eval_file(args.back());
        if (r.exit_requested) {
            tcl_res = kExitSentinel;
            return TCL_ERROR;
        }
        if (!r.ok) return fail(r.error);
        tcl_res = r.output;
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }
    if (cmd == "read_sdc") {
        if (args.size() < 2) return fail("usage: read_sdc <file.sdc>");
        std::string path = resolve_file_path(args.back());
        auto r = eval_file(path);
        if (!r.ok) return fail(r.error);
        os << "[SDC] Read constraints from " << path << "\n";
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    // --- Synthesis & Verification ---
    if (cmd == "compile" || cmd == "compile_ultra") {
        bool gate_clock = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-gate_clock") gate_clock = true;
        }
        std::string err_msg;
        if (!run_compile(cmd == "compile_ultra", gate_clock, os, err_msg)) return fail(err_msg);
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "change_names") {
        // Neo already emits Verilog-safe register/cell/wire names.
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "verify_equiv") {
        if (!is_compiled_) return fail("run compile or compile_ultra before verify_equiv");
        auto eq = formal::check_equiv(pre_opt_snapshot_, design_,
                                      lib_.has_value() ? &(*lib_) : nullptr);
        if (eq.status == formal::EquivStatus::Equivalent) {
            os << "[CEC] PROVEN EQUIVALENT (UNSAT) — "
               << eq.checked_output_bits << " output bits, "
               << eq.checked_dff_bits << " DFF bits, "
               << eq.num_sat_vars << " SAT vars, "
               << eq.num_sat_clauses << " clauses\n";
            tcl_res = "1";
            return flush_redir() ? TCL_OK : TCL_ERROR;
        }
        if (eq.status == formal::EquivStatus::NotEquivalent) {
            os << "[CEC] FAILED: NOT EQUIVALENT (SAT)\n" << eq.counterexample.to_string();
            return fail("formal equivalence check failed");
        }
        return fail(eq.errors.empty() ? "formal check error" : eq.errors.front());
    }

    // --- Reports ---
    if (cmd == "report_area") {
        std::string err_msg;
        if (!ensure_sta_report(err_msg)) return fail(err_msg);
        os << last_sta_->format_report_area(design_.top()->name);
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "report_timing") {
        uint32_t max_paths = 1;
        int sig_digits = 4;
        bool show_nets = false;
        bool use_pba = false;
        std::string group_filter;
        std::string delay_type = "max";
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-max_paths" && i + 1 < args.size()) {
                int v = 1;
                if (parse_int(args[++i], v) && v > 0) max_paths = static_cast<uint32_t>(v);
            } else if (args[i] == "-significant_digits" && i + 1 < args.size()) {
                int v = 4;
                if (parse_int(args[++i], v)) sig_digits = v;
            } else if (args[i] == "-group" && i + 1 < args.size()) {
                group_filter = args[++i];
            } else if (args[i] == "-delay_type" && i + 1 < args.size()) {
                delay_type = args[++i];
            } else if (args[i] == "-pba_mode" && i + 1 < args.size()) {
                std::string pm = args[++i];
                if (pm == "path" || pm == "exhaustive") use_pba = true;
            } else if (args[i] == "-nets" || args[i] == "-input_pins") {
                show_nets = true;
            } else if (args[i] == "-path_type" || args[i] == "-from" || args[i] == "-to") {
                if (i + 1 < args.size()) ++i;
            }
        }
        if (use_pba) {
            if (!has_design_ || !design_.top()) return fail("no current design elaborated");
            if (!lib_.has_value()) return fail("no Liberty library loaded");
            sta::StaConfig scfg;
            scfg.constraints = constraints_;
            scfg.clock_period_ns = constraints_.effective_clock_period(1.0);
            scfg.wire_load_model =
                constraints_.wire_load_model.empty() ? "auto" : constraints_.wire_load_model;
            scfg.max_paths = std::max<uint32_t>(16, max_paths);
            scfg.pba_mode = true;
            auto pba_rep = sta::analyze(*design_.top(), *lib_, scfg);
            if (!pba_rep.ok) return fail(pba_rep.errors.empty() ? "STA failed" : pba_rep.errors.front());
            os << pba_rep.format_report_timing(max_paths, sig_digits, show_nets, group_filter, delay_type);
        } else {
            std::string err_msg;
            if (!ensure_sta_report(err_msg)) return fail(err_msg);
            os << last_sta_->format_report_timing(max_paths, sig_digits, show_nets, group_filter, delay_type);
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "report_qor") {
        std::string err_msg;
        if (!ensure_sta_report(err_msg)) return fail(err_msg);
        os << last_sta_->format_report_qor(design_.top()->name);
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "report_units") {
        os << "****************************************\n"
           << "Report : units\n"
           << "Tool   : Neo Synthesizer\n"
           << "****************************************\n\n"
           << "    Time_unit               : 1.0e-09 Second (ns)\n"
           << "    Capacitance_unit        : 1.0e-12 Farad  (pF)\n"
           << "    Area_unit               : 1.0 um^2\n";
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "report_clocks" || cmd == "report_constraints" || cmd == "report_constraint") {
        os << constraints_.summary();
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "report_power") {
        bool show_hier = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-hierarchy" || args[i] == "-hier") show_hier = true;
        }
        std::string err_msg;
        if (!ensure_sta_report(err_msg)) return fail(err_msg);
        sta::StaConfig scfg;
        scfg.constraints = constraints_;
        scfg.clock_period_ns = constraints_.effective_clock_period(1.0);
        auto prep = sta::analyze_power(*design_.top(), *lib_, *last_sta_, scfg);
        os << prep.format_report_power(design_.top()->name, show_hier);
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "write_sdc") {
        std::string out_file;
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] == '-') continue;
            out_file = args[i];
        }
        if (!out_file.empty()) {
            std::ofstream ofs(out_file);
            if (!ofs) return fail("cannot open SDC output: " + out_file);
            std::unordered_set<std::string> port_set;
            if (has_design_ && design_.top()) {
                for (const auto& w : design_.top()->wires) {
                    if (w.is_port()) port_set.insert(w.name);
                }
            }
            const double cap_scale = lib_.has_value() ? lib_->cap_scale_to_pf : 1.0;
            ofs << constraints_.to_sdc(cap_scale, port_set.empty() ? nullptr : &port_set);
            os << "[SDC] Wrote SDC constraints to " << out_file << "\n";
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    // --- Output Writers ---
    if (cmd == "write" || cmd == "write_file" || cmd == "write_verilog" || cmd == "write_svf") {
        if (!has_design_ || !design_.top()) return fail("no current design to write");
        std::string fmt = (cmd == "write_svf") ? "svf" : "verilog";
        std::string out_file;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "-format" && i + 1 < args.size()) {
                fmt = args[++i];
            } else if ((args[i] == "-output" || args[i] == "-o") && i + 1 < args.size()) {
                out_file = args[++i];
            } else if (args[i] == "-hierarchy") {
                continue;
            } else if (!args[i].empty() && args[i][0] == '-') {
                continue;
            } else if (out_file.empty()) {
                out_file = args[i];
            }
        }
        if (out_file.empty()) return fail("missing -output <file>");

        if (fmt == "ddc") {
            os << "[INFO] Skipping binary Synopsys .ddc output: " << out_file << "\n";
        } else if (fmt == "svf") {
            std::ofstream ofs(out_file);
            if (!ofs) return fail("cannot open SVF output: " + out_file);
            formal::FormalityOptions fopts;
            fopts.rtl_files  = rtl_files_;
            fopts.top_module = design_.top()->name;
            fopts.svf_path   = out_file;
            formal::write_svf(ofs, guidance_, design_, fopts);
            os << "[SVF] Wrote Formality SVF to " << out_file << "\n";
            // Also emit companion sound arithmetic cutpoints script if any `formal_cut` nets exist.
            const std::string cuts_file = out_file + ".cuts.tcl";
            std::ostringstream cuts_ss;
            const size_t ncuts = formal::write_cutpoints_tcl(cuts_ss, design_, fopts);
            if (ncuts > 0) {
                std::ofstream cofs(cuts_file);
                if (cofs) {
                    cofs << cuts_ss.str();
                    os << "[SVF] Wrote " << ncuts << " arithmetic cutpoints to " << cuts_file << "\n";
                }
            }
        } else {
            std::ofstream ofs(out_file);
            if (!ofs) return fail("cannot open Verilog output: " + out_file);
            backend::VerilogWriterOptions wopts;
            backend::write_verilog(ofs, design_, wopts);
            os << "Writing verilog file '" << out_file << "'.\n";
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "start_gui") {
        uint16_t port = 0;
        bool open_browser = true;
        bool wait_mode = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if ((args[i] == "-port" || args[i] == "-p") && i + 1 < args.size()) {
                int v = 0;
                if (!parse_int(args[++i], v) || v < 0 || v > 65535) {
                    return fail("invalid -port value");
                }
                port = static_cast<uint16_t>(v);
            } else if (args[i] == "-no_browser" || args[i] == "-headless") {
                open_browser = false;
            } else if (args[i] == "-wait") {
                wait_mode = true;
            }
        }
        if (has_design_ && design_.top() && lib_.has_value() && !last_sta_.has_value()) {
            std::string sta_err;
            (void)ensure_sta_report(sta_err);
        }
        gui::GuiContext gctx;
        gctx.top_module  = has_design_ ? design_.top() : nullptr;
        gctx.library     = lib_.has_value() ? &(*lib_) : nullptr;
        gctx.sta_report  = last_sta_.has_value() ? &(*last_sta_) : nullptr;
        gctx.hier_design = (hier_snapshot_.has_value() && !hier_snapshot_->empty())
                               ? &(*hier_snapshot_)
                               : nullptr;
        gctx.live_design = has_design_ ? &design_ : nullptr;
        gctx.design_name = gctx.top_module ? gctx.top_module->name : top_module_;

        if (!gui_server_) gui_server_ = std::make_unique<gui::GuiServer>();
        std::string gerr;
        if (gui_server_->is_running() && (port == 0 || port == gui_server_->port())) {
            gui_server_->update_context(gctx);
        } else if (!gui_server_->start(gctx, port, &gerr)) {
            return fail("start_gui failed: " + gerr);
        }
        const std::string gui_url = gui_server_->url();
        os << "[GUI] Neo WebGL2 GUI listening at " << gui_url << "\n";
        if (open_browser) {
            gui::GuiServer::open_in_browser(gui_url);
        }
        if (wait_mode) {
            os << "[GUI] Serving in -wait mode. Press Ctrl-C to exit.\n" << std::flush;
            g_gui_sigint.store(false);
            auto prev = std::signal(SIGINT, gui_sigint_handler);
            while (gui_server_->is_running() && !g_gui_sigint.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            std::signal(SIGINT, prev);
            gui_server_->stop();
        }
        tcl_res = gui_url;
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    if (cmd == "stop_gui") {
        if (gui_server_ && gui_server_->is_running()) {
            gui_server_->stop();
            os << "[GUI] Stopped Neo GUI server.\n";
        }
        tcl_res = "1";
        return flush_redir() ? TCL_OK : TCL_ERROR;
    }

    return fail("unknown command");
}

TclResult TclShell::eval(const std::string& script) {
    TclResult res;
    int rc = Tcl_Eval(interp_, script.c_str());
    const char* s = Tcl_GetStringResult(interp_);
    if (exit_requested_ || (rc == TCL_ERROR && s && std::string(s) == kExitSentinel)) {
        res.ok = true;
        res.exit_requested = true;
        return res;
    }
    if (rc != TCL_OK) {
        res.ok = false;
        res.error = s ? s : "Tcl evaluation error";
    } else {
        res.output = s ? s : "";
    }
    return res;
}

TclResult TclShell::eval_file(const std::string& path) {
    std::string resolved = resolve_file_path(path);
    std::ifstream ifs(resolved);
    if (!ifs) {
        TclResult r;
        r.ok = false;
        r.error = "cannot open Tcl/SDC script: " + path;
        return r;
    }
    std::ostringstream buf;
    buf << ifs.rdbuf();

    std::string prev_dir = script_dir_;
    script_dir_ = fs::path(resolved).parent_path().string();
    auto res = eval(buf.str());
    script_dir_ = prev_dir;
    return res;
}

int TclShell::run_repl(std::istream& in) {
    if (out_) {
        *out_ << "Neo Synthesizer Tcl Shell (Synopsys DC / SDC compatible)\n"
              << "Type 'exit' or Ctrl-D to quit.\n";
    }
    std::string buffer;
    std::string line;
    while (!exit_requested_) {
        if (out_) *out_ << (buffer.empty() ? "neo_shell> " : "        ?> ") << std::flush;
        if (!std::getline(in, line)) break;
        buffer += line;
        buffer += '\n';
        if (!Tcl_CommandComplete(buffer.c_str())) continue;

        auto res = eval(buffer);
        buffer.clear();
        if (res.exit_requested) break;
        if (!res.ok) {
            if (err_) *err_ << "Error: " << res.error << "\n";
        } else if (!res.output.empty() && out_) {
            *out_ << res.output << "\n";
        }
    }
    return 0;
}

} // namespace neo::tcl
