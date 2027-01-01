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

#include "neo/formal/cec.hpp"
#include "neo/frontend/slang_frontend.hpp"
#include "neo/passes/bitblast.hpp"
#include "neo/passes/opt_clean.hpp"
#include "neo/passes/pass.hpp"
#include "neo/passes/proc_lower.hpp"
#include "neo/sta/incremental_sta.hpp"
#include "neo/tcl/tcl_shell.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace neo;

#ifdef NEO_HAS_SLANG
NEO_TEST(tcl_shell_runs_dc_script_with_sdc_redirection_and_formal_cec) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::path("/tmp/neo_tcl_dc_test");
    fs::create_directories(tmp_dir);

    const fs::path sdc_file    = tmp_dir / "alu.sdc";
    const fs::path check_rpt   = tmp_dir / "check.rpt";
    const fs::path area_rpt    = tmp_dir / "area.rpt";
    const fs::path timing_rpt  = tmp_dir / "timing.rpt";
    const fs::path qor_rpt     = tmp_dir / "qor.rpt";
    const fs::path units_rpt   = tmp_dir / "units.rpt";
    const fs::path out_verilog = tmp_dir / "mapped.v";
    const fs::path out_svf     = tmp_dir / "mapped.svf";

    // Write a real Synopsys-style SDC file using collections & remove_from_collection!
    {
        std::ofstream ofs(sdc_file);
        ofs << "create_clock -name clk -period 1.50 [get_ports clk]\n"
            << "set data_in [remove_from_collection [all_inputs] [get_ports {clk rst_n}]]\n"
            << "set_input_delay -clock clk -max 0.12 $data_in\n"
            << "set_input_delay -clock clk -min 0.02 $data_in\n"
            << "set_output_delay -clock clk -max 0.15 [all_outputs]\n"
            << "set_input_transition 0.04 $data_in\n"
            << "set_load 0.01 [all_outputs]\n"
            << "set_clock_uncertainty -setup 0.05 [get_clocks clk]\n"
            << "set_clock_uncertainty -hold 0.01 [get_clocks clk]\n"
            << "set_false_path -from [get_ports rst_n]\n";
    }

    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";

    std::ostringstream script;
    script << "set_app_var target_library [list {" << lib_path << "}]\n"
           << "set_app_var link_library [concat * $target_library]\n"
           << "set_host_options -max_cores 4\n"
           << "set_svf {" << out_svf.string() << "}\n"
           << "analyze -format sverilog {" << rtl_path << "}\n"
           << "elaborate alu_acc\n"
           << "link\n"
           << "source {" << sdc_file.string() << "}\n"
           << "check_design > {" << check_rpt.string() << "}\n"
           << "compile_ultra\n"
           << "change_names -rules verilog -hierarchy\n"
           << "verify_equiv\n"
           << "report_area > {" << area_rpt.string() << "}\n"
           << "report_timing -significant_digits 5 -max_paths 3 -input_pins -nets > {" << timing_rpt.string() << "}\n"
           << "report_qor > {" << qor_rpt.string() << "}\n"
           << "report_units > {" << units_rpt.string() << "}\n"
           << "write -format verilog -hierarchy -output {" << out_verilog.string() << "}\n"
           << "exit\n";

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    auto res = sh.eval(script.str());
    NEO_EXPECT(res.ok);
    NEO_EXPECT(res.exit_requested);

    // Check SDC constraints were parsed accurately.
    NEO_EXPECT_EQ(sh.constraints().clocks.size(), 1u);
    NEO_EXPECT(std::abs(sh.constraints().clocks[0].period_ns - 1.50) < 1e-6);
    NEO_EXPECT(std::abs(sh.constraints().clocks[0].uncertainty_setup_ns - 0.05) < 1e-6);
    NEO_EXPECT(sh.constraints().is_clock_port("clk"));
    NEO_EXPECT(std::abs(sh.constraints().input_delay_max("din", 0.0) - 0.12) < 1e-6);
    NEO_EXPECT(std::abs(sh.constraints().output_delay_max("acc", 0.0) - 0.15) < 1e-6);
    NEO_EXPECT(std::abs(sh.constraints().output_load("acc", 0.0) - 0.01) < 1e-6);
    NEO_EXPECT(sh.constraints().is_false_path("rst_n", "acc_reg_0_"));

    // Verify STA report reflects clock period & uncertainty.
    NEO_EXPECT(sh.last_sta_report().has_value());
    NEO_EXPECT(std::abs(sh.last_sta_report()->clock_period_ns - 1.50) < 1e-6);
    NEO_EXPECT(std::abs(sh.last_sta_report()->clock_uncertainty_ns - 0.05) < 1e-6);
    NEO_EXPECT_EQ(sh.last_sta_report()->seq_cells, 8u);

    // Verify all redirected reports and output netlist/SVF were written non-empty.
    for (const auto& f : {check_rpt, area_rpt, timing_rpt, qor_rpt, units_rpt, out_verilog, out_svf}) {
        NEO_EXPECT(fs::exists(f));
        NEO_EXPECT(fs::file_size(f) > 20u);
    }

    // Check timing report contains expected SDC sections.
    std::ifstream tfs(timing_rpt);
    std::ostringstream tbuf;
    tbuf << tfs.rdbuf();
    NEO_EXPECT(tbuf.str().find("clock uncertainty") != std::string::npos);
    NEO_EXPECT(tbuf.str().find("data required time") != std::string::npos);
    NEO_EXPECT(out.str().find("PROVEN EQUIVALENT (UNSAT)") != std::string::npos);

    fs::remove_all(tmp_dir);
}

NEO_TEST(sdc_uncertainty_and_multicycle_directly_affect_sta_slack) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/counter.sv";

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);

    std::ostringstream init;
    init << "read_liberty {" << lib_path << "}\n"
         << "analyze -format sverilog {" << rtl_path << "}\n"
         << "elaborate counter\n"
         << "create_clock -name clk -period 1.00 [get_ports clk]\n"
         << "compile\n";
    NEO_EXPECT(sh.eval(init.str()).ok);
    NEO_EXPECT(sh.last_sta_report().has_value());
    const double base_slack = sh.last_sta_report()->min_slack_ns;

    // Adding 0.20 ns setup clock uncertainty must tighten slack by exactly 0.20 ns!
    NEO_EXPECT(sh.eval("set_clock_uncertainty -setup 0.20 [get_clocks clk]\nreport_timing\n").ok);
    const double unc_slack = sh.last_sta_report()->min_slack_ns;
    NEO_EXPECT(std::abs((base_slack - unc_slack) - 0.20) < 1e-5);

    // Setting multicycle path = 2 must relax required time by +1.00 ns!
    NEO_EXPECT(sh.eval("set_multicycle_path 2 -setup\nreport_timing\n").ok);
    const double mc_slack = sh.last_sta_report()->min_slack_ns;
    NEO_EXPECT(std::abs((mc_slack - unc_slack) - 1.00) < 1e-5);
}

NEO_TEST(write_sdc_round_trips_cleanly_through_read_sdc) {
    namespace fs = std::filesystem;
    const fs::path sdc_out = fs::path("/tmp/neo_roundtrip_test.sdc");
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";

    // 1. Export SDC from first TclShell session.
    {
        std::ostringstream out, err;
        tcl::TclShell sh(&out, &err);
        std::ostringstream sc;
        sc << "read_liberty {" << lib_path << "}\n"
           << "analyze -format sverilog {" << rtl_path << "}\n"
           << "elaborate alu_acc\n"
           << "create_clock -name clk -period 1.75 [get_ports clk]\n"
           << "set_clock_uncertainty -setup 0.08 [get_clocks clk]\n"
           << "set_clock_uncertainty -hold 0.02 [get_clocks clk]\n"
           << "set_clock_transition 0.05 [get_clocks clk]\n"
           << "set_input_delay -max 0.15 -clock clk [get_ports {din}]\n"
           << "set_output_delay -max 0.20 -clock clk [get_ports {acc}]\n"
           << "set_input_transition 0.04 [get_ports {din}]\n"
           << "set_load 0.015 [get_ports {acc}]\n"
           << "set_false_path -from [get_ports {rst_n}]\n"
           << "set_multicycle_path 2 -setup -from [get_ports {din}]\n"
           << "set_max_transition 0.35 [current_design]\n"
           << "set_max_area 0\n"
           << "write_sdc -nosplit {" << sdc_out.string() << "}\n";
        auto res = sh.eval(sc.str());
        NEO_EXPECT(res.ok);
    }

    // 2. Re-import exported SDC into a brand-new TclShell via read_sdc.
    {
        std::ostringstream out, err;
        tcl::TclShell sh2(&out, &err);
        std::ostringstream sc2;
        sc2 << "read_liberty {" << lib_path << "}\n"
            << "analyze -format sverilog {" << rtl_path << "}\n"
            << "elaborate alu_acc\n"
            << "read_sdc {" << sdc_out.string() << "}\n";
        auto res2 = sh2.eval(sc2.str());
        NEO_EXPECT(res2.ok);
        NEO_EXPECT_EQ(sh2.constraints().clocks.size(), 1u);
        NEO_EXPECT(std::abs(sh2.constraints().clocks[0].period_ns - 1.75) < 1e-6);
        NEO_EXPECT(std::abs(sh2.constraints().clocks[0].uncertainty_setup_ns - 0.08) < 1e-6);
        NEO_EXPECT(std::abs(sh2.constraints().clocks[0].uncertainty_hold_ns - 0.02) < 1e-6);
        NEO_EXPECT(sh2.constraints().clocks[0].transition_ns.has_value());
        NEO_EXPECT(std::abs(*sh2.constraints().clocks[0].transition_ns - 0.05) < 1e-6);
        NEO_EXPECT(std::abs(sh2.constraints().input_delay_max("din", 0.0) - 0.15) < 1e-6);
        NEO_EXPECT(std::abs(sh2.constraints().output_delay_max("acc", 0.0) - 0.20) < 1e-6);
        NEO_EXPECT(std::abs(sh2.constraints().input_slew("din", 0.0) - 0.04) < 1e-6);
        NEO_EXPECT(std::abs(sh2.constraints().output_load("acc", 0.0) - 0.015) < 1e-6);
        NEO_EXPECT(sh2.constraints().is_false_path("rst_n", "acc_reg_0_"));
        NEO_EXPECT_EQ(sh2.constraints().setup_multicycle("din", "acc_reg_0_"), 2);
        NEO_EXPECT(sh2.constraints().max_transition_ns.has_value());
        NEO_EXPECT(std::abs(*sh2.constraints().max_transition_ns - 0.35) < 1e-6);
    }

    fs::remove(sdc_out);
}

NEO_TEST(start_gui_serves_summary_paths_cone_and_overview_over_http) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << rtl_path << "}\n"
       << "elaborate alu_acc\n"
       << "create_clock -name clk -period 1.50 [get_ports clk]\n"
       << "compile\n"
       << "start_gui -port 0 -no_browser\n";
    auto res = sh.eval(sc.str());
    NEO_EXPECT(res.ok);
    NEO_EXPECT(sh.gui_server() != nullptr);
    NEO_EXPECT(sh.gui_server()->is_running());
    const uint16_t port = sh.gui_server()->port();
    NEO_EXPECT(port > 0);

    auto http_get = [&](const std::string& path) -> std::string {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return {};
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            return {};
        }
        std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        (void)::send(fd, req.data(), req.size(), 0);
        std::string resp;
        char buf[4096];
        ssize_t n = 0;
        while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
            resp.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        return resp;
    };

    const std::string r_html = http_get("/");
    NEO_EXPECT(r_html.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_html.find("webgl2") != std::string::npos);

    const std::string r_sum = http_get("/api/summary");
    NEO_EXPECT(r_sum.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_sum.find("\"design\":\"alu_acc\"") != std::string::npos);
    NEO_EXPECT(r_sum.find("\"path_groups\":[") != std::string::npos);

    const std::string r_paths = http_get("/api/paths?max=5");
    NEO_EXPECT(r_paths.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_paths.find("\"steps\"") != std::string::npos);
    NEO_EXPECT(r_paths.find("\"group\":") != std::string::npos);

    const std::string r_cone = http_get("/api/cone?path=0&depth=2");
    NEO_EXPECT(r_cone.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_cone.find("\"nodes\":[") != std::string::npos);

    const std::string r_ov = http_get("/api/overview?color=slack");
    NEO_EXPECT(r_ov.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_ov.find("application/octet-stream") != std::string::npos);

    const std::string r_meta = http_get("/api/overview_meta");
    NEO_EXPECT(r_meta.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_meta.find("\"groups\"") != std::string::npos);

    NEO_EXPECT(sh.eval("stop_gui\n").ok);
    NEO_EXPECT(!sh.gui_server()->is_running());
}

NEO_TEST(group_path_reports_weights_and_sdc_roundtrip) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";
    namespace fs = std::filesystem;
    const fs::path sdc_out = fs::temp_directory_path() / "neo_test_path_groups.sdc";
    fs::remove(sdc_out);

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << rtl_path << "}\n"
       << "elaborate alu_acc\n"
       << "create_clock -name clk -period 1.50 [get_ports clk]\n"
       << "set_input_delay 0.15 -max -clock clk [remove_from_collection [all_inputs] [get_ports clk]]\n"
       << "set_output_delay 0.15 -max -clock clk [all_outputs]\n"
       << "group_path -name MY_IO_OUT -to [all_outputs] -weight 2.5 -critical_range 0.2\n"
       << "group_path -name reg2reg -weight 4.0\n"
       << "compile\n"
       << "report_qor\n"
       << "report_timing -group MY_IO_OUT -max_paths 2\n"
       << "write_sdc {" << sdc_out.string() << "}\n";
    auto res = sh.eval(sc.str());
    NEO_EXPECT(res.ok);
    NEO_EXPECT(out.str().find("Timing Path Group 'MY_IO_OUT'") != std::string::npos);
    NEO_EXPECT(out.str().find("weight 2.50") != std::string::npos);
    NEO_EXPECT(out.str().find("Path Group: MY_IO_OUT") != std::string::npos);

    // Verify write_sdc emits valid group_path and round-trips through read_sdc.
    std::ifstream ifs(sdc_out);
    std::string sdc_txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    NEO_EXPECT(sdc_txt.find("group_path -name {MY_IO_OUT}") != std::string::npos);
    NEO_EXPECT(sdc_txt.find("-weight 2.5") != std::string::npos);

    std::ostringstream out2, err2;
    tcl::TclShell sh2(&out2, &err2);
    std::ostringstream sc2;
    sc2 << "read_liberty {" << lib_path << "}\n"
        << "analyze -format sverilog {" << rtl_path << "}\n"
        << "elaborate alu_acc\n"
        << "read_sdc {" << sdc_out.string() << "}\n";
    auto res2 = sh2.eval(sc2.str());
    NEO_EXPECT(res2.ok);
    NEO_EXPECT(sh2.constraints().path_groups.size() == 2);
    fs::remove(sdc_out);
}

NEO_TEST(dual_tag_sta_prevents_in2reg_shadowing_reg2reg) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    namespace fs = std::filesystem;
    const fs::path sv_path = fs::temp_directory_path() / "neo_test_dual_tag.sv";
    {
        std::ofstream ofs(sv_path);
        ofs << "module dual_tag_demo(\n"
            << "  input  logic clk,\n"
            << "  input  logic en,\n"
            << "  input  logic d_in,\n"
            << "  output logic q_out\n"
            << ");\n"
            << "  logic r1, r2;\n"
            << "  always_ff @(posedge clk) begin\n"
            << "    r1 <= d_in;\n"
            << "    if (en) r2 <= r1;\n"
            << "  end\n"
            << "  assign q_out = r2;\n"
            << "endmodule\n";
    }

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << sv_path.string() << "}\n"
       << "elaborate dual_tag_demo\n"
       << "create_clock -name clk -period 2.00 [get_ports clk]\n"
       // Make primary-input enable deliberately much slower than the 1-mux reg2reg path (r1 -> r2).
       << "set_input_delay 1.10 -max -clock clk [get_ports {en d_in}]\n"
       << "set_output_delay 0.10 -max -clock clk [get_ports q_out]\n"
       << "compile\n"
       << "report_qor\n"
       << "report_timing -group reg2reg -max_paths 2\n"
       << "report_timing -group in2reg -max_paths 2\n";
    auto res = sh.eval(sc.str());
    fs::remove(sv_path);
    NEO_EXPECT(res.ok);
    // Both in2reg AND reg2reg must appear independently (reg2reg must NOT be shadowed by slower en).
    NEO_EXPECT(out.str().find("Timing Path Group 'in2reg'") != std::string::npos);
    NEO_EXPECT(out.str().find("Timing Path Group 'reg2reg'") != std::string::npos);
    NEO_EXPECT(out.str().find("Path Group: reg2reg") != std::string::npos);
    NEO_EXPECT(out.str().find("Path Group: in2reg") != std::string::npos);
}

NEO_TEST(sta_case_analysis_disable_timing_and_sdc_roundtrip) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    namespace fs = std::filesystem;
    const fs::path sv_path = fs::temp_directory_path() / "neo_test_case_analysis.sv";
    const fs::path sdc_out = fs::temp_directory_path() / "neo_test_case_analysis.sdc";
    fs::remove(sdc_out);
    {
        std::ofstream ofs(sv_path);
        ofs << "module case_mux_demo(\n"
            << "  input  logic clk,\n"
            << "  input  logic test_mode,\n"
            << "  input  logic fast_in,\n"
            << "  input  logic slow_test_in,\n"
            << "  output logic y_out\n"
            << ");\n"
            << "  logic mux_y, r;\n"
            << "  assign mux_y = test_mode ? slow_test_in : fast_in;\n"
            << "  always_ff @(posedge clk) r <= mux_y;\n"
            << "  assign y_out = r;\n"
            << "endmodule\n";
    }

    // Without case_analysis, slow_test_in (1.20ns) dominates arrival.
    std::ostringstream out1, err1;
    tcl::TclShell sh1(&out1, &err1);
    std::ostringstream sc1;
    sc1 << "read_liberty {" << lib_path << "}\n"
        << "analyze -format sverilog {" << sv_path.string() << "}\n"
        << "elaborate case_mux_demo\n"
        << "create_clock -name clk -period 2.00 [get_ports clk]\n"
        << "set_input_delay 0.10 -max -clock clk [get_ports {fast_in test_mode}]\n"
        << "set_input_delay 1.20 -max -clock clk [get_ports slow_test_in]\n"
        << "set_output_delay 0.10 -max -clock clk [get_ports y_out]\n"
        << "compile\n"
        << "report_timing -max_paths 1\n";
    auto r1 = sh1.eval(sc1.str());
    NEO_EXPECT(r1.ok);
    const double slack_unconstrained = sh1.last_sta_report()->min_slack_ns;

    // With set_case_analysis 0 on test_mode, slow_test_in is pruned and slack improves dramatically.
    std::ostringstream sc2;
    sc2 << "set_case_analysis 0 [get_ports test_mode]\n"
        << "set_disable_timing *_dummy_cell_* -from A -to Z\n"
        << "report_timing -max_paths 1\n"
        << "write_sdc {" << sdc_out.string() << "}\n";
    auto r2 = sh1.eval(sc2.str());
    NEO_EXPECT(r2.ok);
    NEO_EXPECT(sh1.last_sta_report()->case_constant_nets > 0);
    NEO_EXPECT(sh1.last_sta_report()->min_slack_ns > slack_unconstrained + 0.50);

    // Round-trip set_case_analysis and set_disable_timing via write_sdc -> read_sdc.
    std::ostringstream out3, err3;
    tcl::TclShell sh3(&out3, &err3);
    std::ostringstream sc3;
    sc3 << "read_liberty {" << lib_path << "}\n"
        << "analyze -format sverilog {" << sv_path.string() << "}\n"
        << "elaborate case_mux_demo\n"
        << "read_sdc {" << sdc_out.string() << "}\n";
    auto r3 = sh3.eval(sc3.str());
    NEO_EXPECT(r3.ok);
    NEO_EXPECT(sh3.constraints().case_analysis.count("test_mode") == 1);
    NEO_EXPECT(sh3.constraints().disable_timings.size() == 1);
    fs::remove(sv_path);
    fs::remove(sdc_out);
}

NEO_TEST(sta_hold_timing_pba_and_power_reporting) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << rtl_path << "}\n"
       << "elaborate alu_acc\n"
       << "create_clock -name clk -period 2.00 [get_ports clk]\n"
       << "set_clock_uncertainty -setup 0.05 [get_clocks clk]\n"
       << "set_clock_uncertainty -hold 0.02 [get_clocks clk]\n"
       << "set_input_delay 0.20 -max -clock clk [remove_from_collection [all_inputs] [get_ports clk]]\n"
       << "set_output_delay 0.20 -max -clock clk [all_outputs]\n"
       << "set_switching_activity -toggle_rate 0.25\n"
       << "compile\n"
       << "report_qor\n"
       << "report_timing -delay_type min -max_paths 2\n"
       << "report_timing -delay_type max -pba_mode path -max_paths 2\n"
       << "report_power -hierarchy\n";
    auto res = sh.eval(sc.str());
    NEO_EXPECT(res.ok);
    NEO_EXPECT(out.str().find("Worst Hold Slack:") != std::string::npos);
    NEO_EXPECT(out.str().find("Path Type:  min") != std::string::npos);
    NEO_EXPECT(out.str().find("[PBA]") != std::string::npos);
    NEO_EXPECT(out.str().find("pba slack recovery (vs GBA)") != std::string::npos);
    NEO_EXPECT(out.str().find("Switching Power") != std::string::npos);
    NEO_EXPECT(out.str().find("Total Power") != std::string::npos);
    NEO_EXPECT(sh.last_sta_report().has_value());
    NEO_EXPECT(!sh.last_sta_report()->hold_top_paths.empty());
}

NEO_TEST(sta_multiclock_generated_clock_and_clock_groups) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    namespace fs = std::filesystem;
    const fs::path sv_path = fs::temp_directory_path() / "neo_test_multiclk.sv";
    {
        std::ofstream ofs(sv_path);
        ofs << "module multiclk_demo(\n"
            << "  input  logic clk_fast,\n"
            << "  input  logic clk_slow,\n"
            << "  input  logic d_in,\n"
            << "  output logic q_out\n"
            << ");\n"
            << "  logic r_fast, r_slow;\n"
            << "  always_ff @(posedge clk_fast) r_fast <= d_in;\n"
            << "  always_ff @(posedge clk_slow) r_slow <= r_fast ^ d_in;\n"
            << "  assign q_out = r_slow;\n"
            << "endmodule\n";
    }

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << sv_path.string() << "}\n"
       << "elaborate multiclk_demo\n"
       << "create_clock -name clk_fast -period 2.00 [get_ports clk_fast]\n"
       << "create_generated_clock -name clk_slow -source [get_ports clk_fast] -divide_by 2 [get_ports clk_slow]\n"
       << "set_clock_latency 0.15 [get_clocks clk_slow]\n"
       << "set_input_delay 0.10 -max -clock clk_fast [get_ports d_in]\n"
       << "set_output_delay 0.10 -max -clock clk_slow [get_ports q_out]\n"
       << "compile\n"
       << "report_timing -group reg2reg -max_paths 2\n";
    auto r1 = sh.eval(sc.str());
    NEO_EXPECT(r1.ok);
    NEO_EXPECT(sh.last_sta_report()->num_clocks == 2);
    // Synchronous CDC from clk_fast -> clk_slow must be detected in reg2reg.
    NEO_EXPECT(sh.last_sta_report()->find_path_group("reg2reg") != nullptr);
    NEO_EXPECT(out.str().find("Launch Clk: clk_fast -> Capture Clk: clk_slow") != std::string::npos);

    // Declaring clk_fast and clk_slow asynchronous must cleanly exclude the CDC reg2reg path.
    auto r2 = sh.eval("set_clock_groups -asynchronous -group {clk_fast} -group {clk_slow}\nreport_qor\n");
    NEO_EXPECT(r2.ok);
    NEO_EXPECT(sh.last_sta_report()->find_path_group("reg2reg") == nullptr);
    fs::remove(sv_path);
}

NEO_TEST(incremental_sta_matches_full_sta_on_cell_sizing) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << rtl_path << "}\n"
       << "elaborate alu_acc\n"
       << "create_clock -name clk -period 1.50 [get_ports clk]\n"
       << "set_input_delay 0.10 -max -clock clk [remove_from_collection [all_inputs] [get_ports clk]]\n"
       << "set_output_delay 0.10 -max -clock clk [all_outputs]\n"
       << "compile\n";
    auto res = sh.eval(sc.str());
    NEO_EXPECT(res.ok);

    ir::Module& mod = *sh.design().top();
    const tech::LibertyLibrary& lib = *sh.library();
    sta::StaConfig scfg;
    scfg.constraints = sh.constraints();
    scfg.clock_period_ns = 1.50;
    scfg.wire_load_model = "none";

    auto full_before = sta::analyze(mod, lib, scfg);
    sta::IncrementalSta inc(mod, lib, scfg);
    NEO_EXPECT(std::abs(inc.min_slack_ns() - full_before.min_slack_ns) < 1e-4);

    // Find a combinational cell with a functionally equivalent alternate drive strength and resize it.
    bool tested_resize = false;
    for (ir::CellId cid = 0; cid < mod.cells.size(); ++cid) {
        if (mod.cells[cid].kind != ir::CellKind::TargetCell) continue;
        const auto* lc = lib.find_cell(mod.cells[cid].type_name);
        if (!lc || lc->is_sequential) continue;
        auto eqs = lib.equivalent_cells(*lc);
        for (const auto* alt : eqs) {
            if (alt->name != lc->name) {
                mod.cells[cid].type_name = alt->name;
                inc.update_cell_type(cid, alt->name);
                auto full_after = sta::analyze(mod, lib, scfg);
                NEO_EXPECT(std::abs(inc.min_slack_ns() - full_after.min_slack_ns) < 1e-4);
                NEO_EXPECT(inc.last_forward_visited() > 0);
                tested_resize = true;
                break;
            }
        }
        if (tested_resize) break;
    }
    NEO_EXPECT(tested_resize);
}

NEO_TEST(latch_synthesis_dlh_dll_and_formal_cec) {
    namespace fs = std::filesystem;
    const fs::path sv_path = fs::temp_directory_path() / "neo_test_latch_bank.sv";
    {
        std::ofstream ofs(sv_path);
        ofs << "module latch_bank(\n"
            << "  input  logic       en,\n"
            << "  input  logic       gn,\n"
            << "  input  logic       rst,\n"
            << "  input  logic [3:0] a,\n"
            << "  input  logic [3:0] b,\n"
            << "  output logic [3:0] q_h,\n"
            << "  output logic [3:0] q_l,\n"
            << "  output logic [1:0] q_r\n"
            << ");\n"
            << "  always_latch begin\n"
            << "    if (en) q_h = a ^ b;\n"
            << "  end\n"
            << "  always_latch begin\n"
            << "    if (!gn) q_l = a & b;\n"
            << "  end\n"
            << "  always_latch begin\n"
            << "    if (rst) q_r = 2'b00;\n"
            << "    else if (en) q_r = a[1:0] | b[1:0];\n"
            << "  end\n"
            << "endmodule\n";
    }

    // Build golden bit-level generic IR (ProcLower + Bitblast) for formal SAT CEC.
    frontend::SlangFrontend fe;
    frontend::FrontendOptions fe_opts;
    fe_opts.files = {sv_path.string()};
    fe_opts.top_module = "latch_bank";
    auto fe_res = fe.load(fe_opts);
    NEO_EXPECT(fe_res.ok);
    ir::Design gold_design = std::move(fe_res.design);
    passes::PassManager gold_pm;
    gold_pm.add<passes::ProcLowerPass>();
    gold_pm.add<passes::BitblastPass>();
    auto gpr = gold_pm.run(gold_design);
    NEO_EXPECT(gpr.ok);

    std::vector<fs::path> libs_to_test = {
        fs::path(NEO_LIBS_DIR) / "neo_asic_typical.lib",
        fs::path(NEO_LIBS_DIR).parent_path() / "pdk/nangate45/lib/NangateOpenCellLibrary_typical.lib",
    };

    for (const auto& lib_path : libs_to_test) {
        if (!fs::exists(lib_path)) continue;
        std::ostringstream out, err;
        tcl::TclShell sh(&out, &err);
        std::ostringstream sc;
        sc << "read_liberty {" << lib_path.string() << "}\n"
           << "analyze -format sverilog {" << sv_path.string() << "}\n"
           << "elaborate latch_bank\n"
           << "create_clock -name en -period 2.00 [get_ports en]\n"
           << "create_clock -name gn -period 2.00 [get_ports gn]\n"
           << "set_input_delay 0.10 -max -clock en [get_ports {a b rst}]\n"
           << "set_output_delay 0.10 -max -clock en [get_ports {q_h q_l q_r}]\n"
           << "compile\n"
           << "report_area\n"
           << "report_qor\n";
        auto res = sh.eval(sc.str());
        NEO_EXPECT(res.ok);
        NEO_EXPECT(sh.last_sta_report().has_value());
        NEO_EXPECT(sh.last_sta_report()->latch_cells == 10);

        uint32_t dlh_cnt = 0, dll_cnt = 0;
        const ir::Module& gate_mod = *sh.design().top();
        const tech::LibertyLibrary& lib = *sh.library();
        for (const auto& c : gate_mod.cells) {
            if (c.kind != ir::CellKind::TargetCell) continue;
            const auto* lc = lib.find_cell(c.type_name);
            if (!lc || !lc->is_latch || !lc->latch.has_value()) continue;
            if (lc->latch->enable_active_high) ++dlh_cnt;
            else ++dll_cnt;
        }
        NEO_EXPECT(dlh_cnt == 6); // 4 from q_h + 2 from q_r
        NEO_EXPECT(dll_cnt == 4); // 4 from q_l

        // Verify Nangate45 latch sizing family discovery (DLH_X1 <-> DLH_X2).
        if (const auto* dlh1 = lib.find_cell("DLH_X1"); dlh1 && lib.find_cell("DLH_X2")) {
            auto eqs = lib.equivalent_cells(*dlh1);
            NEO_EXPECT(eqs.size() >= 2);
        }

        // Formal SAT equivalence check between golden RTL and mapped DLH/DLL netlist.
        auto eq = formal::check_equiv(*gold_design.top(), gate_mod, &lib);
        NEO_EXPECT(eq.status == formal::EquivStatus::Equivalent);
        NEO_EXPECT(eq.checked_dff_bits == 10);
    }

    fs::remove(sv_path);
}

NEO_TEST(sta_latch_time_borrowing_and_max_time_borrow) {
    namespace fs = std::filesystem;
    const fs::path sv_path  = fs::temp_directory_path() / "neo_test_latch_borrow.sv";
    const fs::path sdc_path = fs::temp_directory_path() / "neo_test_latch_borrow.sdc";
    {
        std::ofstream ofs(sv_path);
        ofs << "module latch_pipe_borrow(\n"
            << "  input  logic       clk,\n"
            << "  input  logic [7:0] a,\n"
            << "  input  logic [7:0] b,\n"
            << "  output logic [7:0] q_out\n"
            << ");\n"
            << "  logic [7:0] ra, rb, s1, lat_q;\n"
            << "  always_ff @(posedge clk) begin\n"
            << "    ra <= a;\n"
            << "    rb <= b;\n"
            << "  end\n"
            << "  // Deep Stage 1 (> half-cycle) feeds active-low transparent latch DLL_X1.\n"
            << "  assign s1 = ((ra + rb) + (ra ^ 8'h5A)) ^ ((ra - rb) + (rb ^ 8'hA5));\n"
            << "  always_latch begin\n"
            << "    if (!clk) lat_q = s1;\n"
            << "  end\n"
            << "  // Fast Stage 2 (single inverter) absorbs borrowed time before posedge DFF.\n"
            << "  always_ff @(posedge clk) begin\n"
            << "    q_out <= ~lat_q;\n"
            << "  end\n"
            << "endmodule\n";
    }

    const fs::path lib_path = fs::path(NEO_LIBS_DIR) / "neo_asic_typical.lib";
    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path.string() << "}\n"
       << "analyze -format sverilog {" << sv_path.string() << "}\n"
       << "elaborate latch_pipe_borrow\n"
       << "create_clock -name clk -period 4.00 [get_ports clk]\n"
       << "set_input_delay 0.05 -max -clock clk [get_ports {a b}]\n"
       << "set_output_delay 0.05 -max -clock clk [get_ports q_out]\n"
       << "compile\n"
       << "report_timing -max_paths 4\n";
    auto r0 = sh.eval(sc.str());
    NEO_EXPECT(r0.ok);
    NEO_EXPECT(sh.last_sta_report().has_value());
    NEO_EXPECT(sh.last_sta_report()->latch_cells == 8);

    // Measure Stage-1 arrival at the latch D endpoint from the relaxed run, then pick a clock
    // period T where T/2 < arr_s1 < T - stage2_delay so DLL_X1 MUST borrow time to close!
    double arr_s1 = 0.0;
    for (const auto& tp : sh.last_sta_report()->top_paths) {
        if (tp.is_latch_endpoint) arr_s1 = std::max(arr_s1, tp.data_arrival_ns);
    }
    NEO_EXPECT(arr_s1 > 0.20);
    const double period_borrow = arr_s1 * 1.45; // T/2 = 0.725 * arr_s1 -> needs 0.275 * arr_s1 borrow!

    out.str("");
    std::ostringstream sc_borrow;
    sc_borrow << "create_clock -name clk -period " << period_borrow << " [get_ports clk]\n"
              << "report_timing -max_paths 5\n";
    auto r1 = sh.eval(sc_borrow.str());
    NEO_EXPECT(r1.ok);
    const auto& rep_borrow = *sh.last_sta_report();
    NEO_EXPECT(rep_borrow.max_time_borrowed_ns > 0.05);
    NEO_EXPECT(rep_borrow.min_slack_ns >= -1e-5); // Both Stage 1 (borrowed) and Stage 2 PASS!
    NEO_EXPECT(out.str().find("time borrowed from endpoint") != std::string::npos);

    // Disabling time borrowing via set_max_time_borrow 0.0 must expose the Stage-1 setup violation.
    auto r2 = sh.eval("set_max_time_borrow 0.0\nreport_qor\n");
    NEO_EXPECT(r2.ok);
    const auto& rep_noborrow = *sh.last_sta_report();
    NEO_EXPECT(rep_noborrow.max_time_borrowed_ns < 1e-6);
    NEO_EXPECT(rep_noborrow.min_slack_ns < -0.05);

    // Capping time borrowing below the required amount clamps borrowed time and round-trips SDC.
    auto r3 = sh.eval("set_max_time_borrow 0.05\nreport_qor\nwrite_sdc {" + sdc_path.string() + "}\n");
    NEO_EXPECT(r3.ok);
    const auto& rep_cap = *sh.last_sta_report();
    NEO_EXPECT(rep_cap.max_time_borrowed_ns <= 0.05 + 1e-6);
    NEO_EXPECT(rep_cap.min_slack_ns < -0.01);

    // Re-read the emitted SDC and verify set_max_time_borrow round-tripped cleanly.
    std::ostringstream sdc_text;
    {
        std::ifstream ifs(sdc_path);
        sdc_text << ifs.rdbuf();
    }
    NEO_EXPECT(sdc_text.str().find("set_max_time_borrow 0.05 [current_design]") != std::string::npos);
    // Clear borrowing cap, reload from SDC, and confirm the 0.05 ns cap is restored.
    auto r4 = sh.eval("set_max_time_borrow 9.0\nread_sdc {" + sdc_path.string() + "}\nreport_qor\n");
    NEO_EXPECT(r4.ok);
    NEO_EXPECT(sh.last_sta_report()->max_time_borrowed_ns <= 0.05 + 1e-6);

    fs::remove(sv_path);
    fs::remove(sdc_path);
}

NEO_TEST(sta_dlh_latch_borrowing_and_hold_check) {
    namespace fs = std::filesystem;
    const fs::path sv_path = fs::temp_directory_path() / "neo_test_dlh_borrow.sv";
    {
        std::ofstream ofs(sv_path);
        ofs << "module dlh_pipe(\n"
            << "  input  logic       clk,\n"
            << "  input  logic [7:0] a,\n"
            << "  input  logic [7:0] b,\n"
            << "  output logic [7:0] q_out\n"
            << ");\n"
            << "  logic [7:0] ra, rb, s1, lat_q;\n"
            << "  always_ff @(posedge clk) begin\n"
            << "    ra <= a;\n"
            << "    rb <= b;\n"
            << "  end\n"
            << "  assign s1 = ((ra + rb) + (ra ^ 8'h3C)) ^ ((ra - rb) + (rb ^ 8'hC3));\n"
            << "  always_latch begin\n"
            << "    if (clk) lat_q = s1;\n"
            << "  end\n"
            << "  always_ff @(posedge clk) begin\n"
            << "    q_out <= ~lat_q;\n"
            << "  end\n"
            << "endmodule\n";
    }

    const fs::path lib_path =
        fs::path(NEO_LIBS_DIR).parent_path() / "pdk/nangate45/lib/NangateOpenCellLibrary_typical.lib";
    const fs::path use_lib = fs::exists(lib_path)
                                 ? lib_path
                                 : (fs::path(NEO_LIBS_DIR) / "neo_asic_typical.lib");

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << use_lib.string() << "}\n"
       << "analyze -format sverilog {" << sv_path.string() << "}\n"
       << "elaborate dlh_pipe\n"
       << "create_clock -name clk -period 4.00 [get_ports clk]\n"
       << "set_input_delay 0.05 -max -clock clk [get_ports {a b}]\n"
       << "set_output_delay 0.05 -max -clock clk [get_ports q_out]\n"
       << "compile\n"
       << "report_timing -max_paths 4\n";
    auto r0 = sh.eval(sc.str());
    NEO_EXPECT(r0.ok);
    NEO_EXPECT(sh.last_sta_report()->latch_cells == 8);

    double arr_s1 = 0.0;
    for (const auto& tp : sh.last_sta_report()->top_paths) {
        if (tp.is_latch_endpoint) arr_s1 = std::max(arr_s1, tp.data_arrival_ns);
    }
    NEO_EXPECT(arr_s1 > 0.10);

    // Active-high DLH_X1 opens at T and closes at 1.5*T; pick T = 0.85 * arr_s1 so Stage 1
    // borrows ~0.15 * arr_s1 into [T, 1.5*T] and still passes setup on both stages!
    const double period_borrow = arr_s1 * 0.85;
    out.str("");
    std::ostringstream sc1;
    sc1 << "create_clock -name clk -period " << period_borrow << " [get_ports clk]\n"
        << "report_timing -max_paths 4\n"
        << "report_timing -delay_type min -max_paths 2\n";
    auto r1 = sh.eval(sc1.str());
    NEO_EXPECT(r1.ok);
    const auto& rep1 = *sh.last_sta_report();
    NEO_EXPECT(rep1.max_time_borrowed_ns > 0.02);
    NEO_EXPECT(rep1.min_slack_ns >= -1e-5);
    NEO_EXPECT(!rep1.hold_top_paths.empty());
    NEO_EXPECT(out.str().find("time borrowed from endpoint") != std::string::npos);

    // Disabling borrowing causes Stage-1 setup failure at the DLH opening edge.
    auto r2 = sh.eval("set_max_time_borrow 0.0\nreport_qor\n");
    NEO_EXPECT(r2.ok);
    NEO_EXPECT(sh.last_sta_report()->min_slack_ns < -0.02);

    fs::remove(sv_path);
}

NEO_TEST(gui_hierarchical_design_view_and_tree_api) {
    const std::string lib_path = std::string(NEO_LIBS_DIR) + "/neo_asic_typical.lib";
    const std::string rtl_path = std::string(NEO_TEST_FIXTURES_DIR) + "/hier_alu_acc.sv";

    std::ostringstream out, err;
    tcl::TclShell sh(&out, &err);
    std::ostringstream sc;
    sc << "read_liberty {" << lib_path << "}\n"
       << "analyze -format sverilog {" << rtl_path << "}\n"
       << "elaborate alu_acc\n"
       << "create_clock -name clk -period 1.50 [get_ports clk]\n"
       << "compile\n"
       << "start_gui -port 0 -no_browser\n";
    auto res = sh.eval(sc.str());
    NEO_EXPECT(res.ok);
    NEO_EXPECT(sh.gui_server() != nullptr && sh.gui_server()->is_running());
    const uint16_t port = sh.gui_server()->port();

    auto http_get = [&](const std::string& path) -> std::string {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return {};
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            return {};
        }
        std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        (void)::send(fd, req.data(), req.size(), 0);
        std::string resp;
        char buf[4096];
        ssize_t n = 0;
        while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
            resp.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        return resp;
    };

    const std::string r_root = http_get("/api/hierarchy?path=");
    NEO_EXPECT(r_root.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_root.find("\"module_name\":\"alu_acc\"") != std::string::npos);
    NEO_EXPECT(r_root.find("\"inst_name\":\"u_alu\"") != std::string::npos);
    NEO_EXPECT(r_root.find("\"total_modules\":2") != std::string::npos);

    const std::string r_flt = http_get("/api/hierarchy?filter=u_alu");
    NEO_EXPECT(r_flt.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_flt.find("\"path\":\"u_alu\"") != std::string::npos);

    const std::string r_top_view = http_get("/api/hier_view?path=");
    NEO_EXPECT(r_top_view.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_top_view.find("\"name\":\"u_alu\"") != std::string::npos);
    NEO_EXPECT(r_top_view.find("\"cat\":5") != std::string::npos);
    NEO_EXPECT(r_top_view.find("\"target_path\":\"u_alu\"") != std::string::npos);
    NEO_EXPECT(r_top_view.find("\"width\":8") != std::string::npos);

    const std::string r_sub_view = http_get("/api/hier_view?path=u_alu");
    NEO_EXPECT(r_sub_view.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_sub_view.find("\"path\":\"u_alu\"") != std::string::npos);
    NEO_EXPECT(r_sub_view.find("a[7:0]") != std::string::npos);
    NEO_EXPECT(r_sub_view.find("y[7:0]") != std::string::npos);

    const std::string r_mapped = http_get("/api/hier_view?path=&view=mapped");
    NEO_EXPECT(r_mapped.find("200 OK") != std::string::npos);
    NEO_EXPECT(r_mapped.find("\"view\":\"mapped\"") != std::string::npos);

    NEO_EXPECT(sh.eval("stop_gui\n").ok);
}
#endif
