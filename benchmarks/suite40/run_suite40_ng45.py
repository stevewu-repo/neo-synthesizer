#!/usr/bin/env python3
# Copyright 2026 Steve Wu
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Portable Neo Synthesizer runner for the 40-design SystemVerilog benchmark suite
(suite_a: 20 designs + suite_b: 20 designs) on open-source Nangate FreePDK45.

Usage (from repository root):
    python3 benchmarks/suite40/run_suite40_ng45.py
    python3 benchmarks/suite40/run_suite40_ng45.py --suite a --jobs 4
    python3 benchmarks/suite40/run_suite40_ng45.py --filter mac32_pipe
"""
import argparse
import concurrent.futures
import csv
import os
import re
import subprocess
import sys
import time
from pathlib import Path


def load_manifest(base_dir: Path, suite: str):
    csv_path = base_dir / f"manifest_{suite}.csv"
    rtl_dir = base_dir / f"suite_{suite}"
    entries = []
    with open(csv_path, newline="") as f:
        for row in csv.reader(f):
            if not row or row[0].strip().startswith("#"):
                continue
            idx, name, t28_period, desc = row[0].strip(), row[1].strip(), float(row[2].strip()), row[3].strip()
            # Scale 28nm reference period by ~2.0x for Nangate45 typical (1.1V 25C)
            ng45_period = round(t28_period * 2.0, 2)
            sv_path = rtl_dir / f"{idx}_{name}.sv"
            if not sv_path.exists():
                sv_path = rtl_dir / f"{name}.sv"
            entries.append((suite, idx, name, ng45_period, sv_path, desc))
    return entries


def run_one(repo_root: Path, neo_bin: Path, lib_path: Path, out_root: Path, entry):
    suite, idx, name, period, sv_path, desc = entry
    tag = f"{suite}_{idx}_{name}"
    case_out = out_root / tag
    case_out.mkdir(parents=True, exist_ok=True)
    tcl_path = case_out / "run.tcl"

    tcl = f"""set_app_var target_library [list "{lib_path}"]
set_app_var link_library   [list "*" "{lib_path}"]
set_app_var verilogout_no_tri true

set_dont_use [get_lib_cells */*FILL*]
set_dont_use [get_lib_cells */*ANTENNA*]
set_dont_use [get_lib_cells */*TIE*]
set_dont_use [get_lib_cells */*CLKBUF*]

analyze -format sverilog -lib WORK "{sv_path}"
elaborate {name} -lib WORK
current_design {name}
link
uniquify

create_clock -name clk -period {period:.2f} [get_ports clk]
set_clock_uncertainty -setup 0.10 [all_clocks]
set_clock_transition 0.08 [all_clocks]
set all_in_ex_clk [remove_from_collection [all_inputs] [get_ports clk]]
set_input_delay  0.20 -max -clock clk $all_in_ex_clk
set_output_delay 0.20 -max -clock clk [all_outputs]
set_driving_cell -lib_cell DFF_X1 -pin Q $all_in_ex_clk
set_load 10.0 [all_outputs]
if {{[sizeof_collection [get_ports -quiet rst_n]] > 0}} {{
    set_false_path -from [get_ports rst_n]
}}
set_max_transition 0.35 [current_design]
set_max_area 0

compile_ultra

write -format verilog -hierarchy -output "{case_out}/{name}.v"
write_sdc -nosplit "{case_out}/{name}.sdc"
report_qor > "{case_out}/qor.rpt"
report_area > "{case_out}/area.rpt"
report_timing -max_paths 5 -delay_type max > "{case_out}/timing.rpt"
exit
"""
    tcl_path.write_text(tcl)
    t0 = time.time()
    proc = subprocess.run(
        [str(neo_bin), "-f", str(tcl_path)],
        cwd=str(repo_root),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    dt = time.time() - t0
    (case_out / "neo.log").write_text(proc.stdout)

    wns = "N/A"
    area = "N/A"
    cells = "N/A"
    qor_file = case_out / "qor.rpt"
    if qor_file.exists():
        txt = qor_file.read_text()
        m = re.search(r"Critical Path Slack:\s+([-+0-9.]+)", txt)
        if m:
            wns = m.group(1)
        m = re.search(r"Cell Area:\s+([0-9.]+)", txt)
        if m:
            area = m.group(1)
        m = re.search(r"Leaf Cell Count:\s+([0-9]+)", txt)
        if m:
            cells = m.group(1)
    return (tag, period, proc.returncode, wns, area, cells, dt)


def main():
    ap = argparse.ArgumentParser(description="Run Suite40 SystemVerilog benchmarks on Nangate45")
    ap.add_argument("--suite", choices=["a", "b", "all"], default="all")
    ap.add_argument("--filter", default="", help="Substring filter on design name")
    ap.add_argument("--jobs", type=int, default=4, help="Parallel Neo jobs")
    ap.add_argument("--neo", default="build/neo", help="Path to neo executable")
    ap.add_argument("--strict-timing", action="store_true",
                    help="Return non-zero exit code if any design has negative WNS")
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parents[2]
    suite_dir = repo_root / "benchmarks" / "suite40"
    neo_bin = (repo_root / args.neo).resolve()
    lib_path = repo_root / "pdk" / "nangate45" / "lib" / "NangateOpenCellLibrary_typical.lib"
    out_root = suite_dir / "out_ng45"
    out_root.mkdir(parents=True, exist_ok=True)

    if not neo_bin.exists():
        print(f"ERROR: Neo binary not found at {neo_bin}. Build with: cmake -B build && cmake --build build -j", file=sys.stderr)
        return 1

    suites = ["a", "b"] if args.suite == "all" else [args.suite]
    entries = []
    for s in suites:
        entries.extend(load_manifest(suite_dir, s))
    if args.filter:
        entries = [e for e in entries if args.filter in e[2]]

    print(f"Running {len(entries)} Suite40 benchmarks on Nangate45 with {args.jobs} parallel jobs...")
    print(f"{'Benchmark':<28} {'Period':>7} {'RC':>3} {'WNS(ns)':>9} {'Area(um2)':>11} {'Cells':>7} {'Time(s)':>8}")
    print("-" * 80)

    failures = 0
    timing_met = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        futs = [ex.submit(run_one, repo_root, neo_bin, lib_path, out_root, e) for e in entries]
        for fut in concurrent.futures.as_completed(futs):
            tag, period, rc, wns, area, cells, dt = fut.result()
            if rc != 0:
                failures += 1
            else:
                try:
                    if float(wns) >= 0.0:
                        timing_met += 1
                except ValueError:
                    pass
            print(f"{tag:<28} {period:>7.2f} {rc:>3d} {wns:>9} {area:>11} {cells:>7} {dt:>8.1f}", flush=True)

    print("-" * 80)
    print(f"Synthesized: {len(entries) - failures}/{len(entries)} | Timing MET (WNS >= 0): {timing_met}/{len(entries)}. Outputs in {out_root}")
    if failures:
        return 1
    if args.strict_timing and timing_met < len(entries):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
