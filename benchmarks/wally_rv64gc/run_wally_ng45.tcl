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

# Portable Neo Synthesizer script: CORE-V Wally RV64GC SoC Core on Nangate45 + FakeRAM45
# Run from repository root: ./build/neo -f benchmarks/wally_rv64gc/run_wally_ng45.tcl

set BASE    benchmarks/wally_rv64gc
set PDK     pdk/nangate45
set OUT_DIR $BASE/out_ng45
file mkdir $OUT_DIR

set_svf $OUT_DIR/wally_rv64gc_ng45.svf

set STD_LIB $PDK/lib/NangateOpenCellLibrary_typical.lib
set SRAM_LIBS [list \
    $PDK/lib/fakeram45_64x64.lib \
    $PDK/lib/fakeram45_64x62.lib \
    $PDK/lib/fakeram45_64x32.lib \
    $PDK/lib/fakeram45_512x64.lib \
]

set_app_var target_library [list $STD_LIB]
set_app_var link_library   [concat [list "*" $STD_LIB] $SRAM_LIBS]
set_app_var search_path    [list $BASE/hdl $BASE/config]
set_app_var verilogout_no_tri true

set_dont_use [get_lib_cells */*FILL*]
set_dont_use [get_lib_cells */*ANTENNA*]
set_dont_use [get_lib_cells */*TIE*]
set_dont_use [get_lib_cells */*CLKBUF*]

# Analyze package cvw.sv first, then all remaining SystemVerilog RTL
analyze -format sverilog -lib WORK $BASE/hdl/cvw.sv
foreach f [lsort [glob -nocomplain $BASE/hdl/*.sv]] {
    if {[file tail $f] eq "cvw.sv"} continue
    analyze -format sverilog -lib WORK $f
}

elaborate wally_rv64gc_soc_core -lib WORK
current_design wally_rv64gc_soc_core
link
uniquify

# 200 MHz (5.00 ns) target on Nangate FreePDK45 (typical 1.1V 25C)
create_clock -name clk -period 5.00 [get_ports clk]
set_clock_uncertainty -setup 0.15 [all_clocks]
set_clock_uncertainty -hold  0.05 [all_clocks]
set_clock_transition 0.10 [all_clocks]

set all_in_ex_clk [remove_from_collection [all_inputs] [get_ports clk]]
set_input_delay  0.50 -max -clock clk $all_in_ex_clk
set_output_delay 0.50 -max -clock clk [all_outputs]
set_driving_cell -lib_cell DFF_X1 -pin Q $all_in_ex_clk
set_load 10.0 [all_outputs]

set_false_path -from [get_ports reset_ext]
set_max_transition 0.40 [current_design]
set_max_area 0

compile_ultra -gate_clock

change_names -rules verilog -hierarchy

write -format verilog -hierarchy -output $OUT_DIR/wally_rv64gc_ng45.v
write_sdc -nosplit $OUT_DIR/wally_rv64gc_ng45.sdc

report_qor                                   > $OUT_DIR/qor.rpt
report_area -hierarchy                       > $OUT_DIR/area.rpt
report_timing -max_paths 20 -delay_type max  > $OUT_DIR/timing_setup.rpt
check_design                                 > $OUT_DIR/check_design_post.rpt

report_qor
report_area
report_timing -max_paths 3 -delay_type max

set_svf -off
exit
