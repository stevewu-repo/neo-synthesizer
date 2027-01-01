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

# Portable Neo Synthesizer script: NVIDIA NVDLA nv_small @ 600 MHz on Nangate45
# Run from repository root: ./build/neo -f benchmarks/nvdla_nv_small/run_nv_small_600.tcl

set BASE     benchmarks/nvdla_nv_small
set VMOD     $BASE/vmod
set PDK      pdk/nangate45
set SRAMS    $PDK/srams
set WRAPS    $BASE/sram_wrappers
set OUT_DIR  $BASE/out_600
file mkdir $OUT_DIR

set_svf $OUT_DIR/nv_small_ng45_600.svf

set STD_LIB   $PDK/lib/NangateOpenCellLibrary_typical.lib
set SRAM_LIBS [glob -nocomplain $SRAMS/*/*.lib]

set_app_var target_library [list $STD_LIB]
set_app_var link_library   [concat [list "*" $STD_LIB] $SRAM_LIBS]

# Include directories for NVDLA `include headers
set inc_dirs [list . $BASE $VMOD/include $VMOD/vlibs]
foreach d [glob -nocomplain -type d $VMOD/nvdla/*] {
    lappend inc_dirs $d
}
set_app_var search_path $inc_dirs
set_app_var verilogout_no_tri true

set_dont_use [get_lib_cells */*FILL*]
set_dont_use [get_lib_cells */*ANTENNA*]
set_dont_use [get_lib_cells */*TIE*]
set_dont_use [get_lib_cells */*CLKBUF*]

# 1. Global defines for NVDLA nv_small synthesis
analyze -format sverilog -lib WORK -define {SYNTHESIS=1 DESIGNWARE_NOEXIST=1 VLIB_BYPASS_POWER_CG=1} $BASE/nv_small_defines.v

# 2. NVDLA nv_ram_* wrappers (fakeram45_* remain intact as Liberty macros)
foreach f [glob -nocomplain $WRAPS/*.v] {
    analyze -format sverilog -lib WORK $f
}

# 3. NVDLA vlibs
foreach f [glob -nocomplain $VMOD/vlibs/*.v] {
    analyze -format sverilog -lib WORK $f
}

# 4. All generated nv_small RTL (skipping 3 disabled SDP_LUT/SDP_EW files)
foreach d [glob -nocomplain -type d $VMOD/nvdla/*] {
    foreach f [glob -nocomplain $d/*.v] {
        if {[string match "*SDP_HLS_Y_*" $f] || [string match "*SDP_CORE_Y_lut*" $f]} continue
        analyze -format sverilog -lib WORK $f
    }
}

elaborate NV_nvdla -lib WORK
current_design NV_nvdla
link
uniquify

# 600 MHz (1.67 ns) stretch target on Nangate FreePDK45 (typical 1.1V 25C)
create_clock -name dla_core_clk -period 1.67 [get_ports dla_core_clk]
create_clock -name dla_csb_clk  -period 1.67 [get_ports dla_csb_clk]
set_clock_uncertainty -setup 0.15 [all_clocks]
set_clock_uncertainty -hold  0.05 [all_clocks]
set_clock_transition 0.10 [all_clocks]

set all_in_ex_clk [remove_from_collection [all_inputs] [get_ports {dla_core_clk dla_csb_clk}]]
set_input_delay  0.30 -max -clock dla_core_clk $all_in_ex_clk
set_output_delay 0.30 -max -clock dla_core_clk [all_outputs]
set_driving_cell -lib_cell DFF_X1 -pin Q $all_in_ex_clk
# Nangate45 lib cap unit is 1 ff, so 10.0 ff = 0.010 pF
set_load 10.0 [all_outputs]

set_false_path -from [get_ports dla_reset_rstn]
set_false_path -from [get_ports direct_reset_]
set_false_path -from [get_ports test_mode]
set_false_path -from [get_ports global_clk_ovr_on]
set_false_path -from [get_ports tmc2slcg_disable_clock_gating]
set_max_transition 0.40 [current_design]
set_max_area 0

set_fix_multiple_port_nets -all -buffer_constants

compile_ultra -gate_clock

change_names -rules verilog -hierarchy

write -format verilog -hierarchy -output $OUT_DIR/nv_small_ng45_600.v
write_sdc -nosplit $OUT_DIR/nv_small_ng45_600.sdc

report_qor                                   > $OUT_DIR/qor.rpt
report_area -hierarchy                       > $OUT_DIR/area.rpt
report_timing -max_paths 20 -delay_type max  > $OUT_DIR/timing_setup.rpt
check_design                                 > $OUT_DIR/check_design_post.rpt

report_qor
report_area
report_timing -max_paths 3 -delay_type max

set_svf -off
exit
