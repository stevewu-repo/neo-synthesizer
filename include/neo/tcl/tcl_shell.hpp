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

#pragma once

#include "neo/formal/guidance.hpp"
#include "neo/gui/gui_server.hpp"
#include "neo/ir/design.hpp"
#include "neo/sta/sdc.hpp"
#include "neo/sta/sta.hpp"
#include "neo/tech/liberty.hpp"

#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct Tcl_Interp;

namespace neo::tcl {

struct TclResult {
    bool ok = true;
    bool exit_requested = false;
    std::string output;
    std::string error;
};

/// Embedded Tcl shell supporting Synopsys DC scripts (.tcl), SDC constraints (.sdc),
/// interactive REPL, collections ([get_ports], [all_inputs], [remove_from_collection]),
/// and command output redirection (> / >>).
class TclShell {
public:
    TclShell(std::ostream* out = &std::cout, std::ostream* err = &std::cerr);
    ~TclShell();

    TclShell(const TclShell&) = delete;
    TclShell& operator=(const TclShell&) = delete;

    /// Evaluate a Tcl/DC/SDC command string.
    TclResult eval(const std::string& script);

    /// Source and evaluate a Tcl/DC/SDC script file.
    TclResult eval_file(const std::string& path);

    /// Run an interactive REPL reading commands from `in` until EOF or `exit`.
    int run_repl(std::istream& in = std::cin);

    /// Pre-attach an already-loaded Design / Liberty library (e.g. for `neo synth --sdc`).
    void attach_design(ir::Design design);
    void attach_library(tech::LibertyLibrary lib);

    const sta::TimingConstraints& constraints() const { return constraints_; }
    sta::TimingConstraints& constraints() { return constraints_; }
    const ir::Design& design() const { return design_; }
    ir::Design& design() { return design_; }
    const std::optional<tech::LibertyLibrary>& library() const { return lib_; }
    const std::optional<sta::StaReport>& last_sta_report() const { return last_sta_; }
    const gui::GuiServer* gui_server() const { return gui_server_.get(); }
    bool exit_requested() const { return exit_requested_; }

    /// Public for internal C-callback dispatch.
    struct Collection {
        enum class Kind { Generic, Port, Clock, Cell, LibCell, Net };
        Kind kind = Kind::Generic;
        std::vector<std::string> items;
    };

    int dispatch_command(const std::string& cmd_name,
                         const std::vector<std::string>& raw_args,
                         std::string& tcl_result_out);

private:
    void register_commands();
    std::string make_collection(Collection::Kind kind, std::vector<std::string> items);
    std::vector<std::string> expand_arg_items(const std::string& arg) const;
    std::vector<std::string> split_tcl_list(const std::string& s) const;
    std::string resolve_file_path(const std::string& raw_path) const;
    bool ensure_libraries_loaded(std::ostream& os, std::string& err_out);
    bool ensure_sta_report(std::string& err_out);
    bool run_compile(bool ultra, bool gate_clock, std::ostream& os, std::string& err_out);

    Tcl_Interp* interp_ = nullptr;
    std::ostream* out_  = &std::cout;
    std::ostream* err_  = &std::cerr;

    std::unordered_map<std::string, std::string> app_vars_;
    std::unordered_map<std::string, Collection> collections_;
    uint64_t next_col_id_ = 1;

    std::vector<std::string> rtl_files_;
    std::vector<std::string> include_dirs_;
    std::vector<std::string> rtl_defines_;
    std::string top_module_;
    std::string svf_path_;
    std::string script_dir_;

    ir::Design design_;
    ir::Design pre_opt_snapshot_;
    bool has_design_   = false;
    bool is_compiled_  = false;
    bool exit_requested_ = false;

    formal::GuidanceLog guidance_;
    std::optional<gui::HierDesign> hier_snapshot_;
    std::optional<tech::LibertyLibrary> lib_;
    sta::TimingConstraints constraints_;
    std::optional<sta::StaReport> last_sta_;
    std::unique_ptr<gui::GuiServer> gui_server_;
};

} // namespace neo::tcl
