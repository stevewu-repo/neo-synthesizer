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

cmake_minimum_required(VERSION 3.24)
project(neo_synthesizer VERSION 0.1.0 LANGUAGES CXX)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(NEO_ENABLE_SLANG "Fetch and link MikePopoloski/slang for SystemVerilog parsing" ON)
option(NEO_ENABLE_ABC   "Enable hybrid berkeley-abc AIG optimization and techmapping backend" ON)
option(NEO_FETCH_ABC    "Automatically download and build berkeley-abc into build/neo-abc" ON)
option(NEO_BUILD_TESTS  "Build unit and pipeline tests" ON)
set(NEO_SLANG_TAG "v8.0" CACHE STRING "Git tag for MikePopoloski/slang FetchContent")
set(NEO_ABC_REV   "f53b0162cdf382f6e504949431fb3a4b3503427e" CACHE STRING "Pinned berkeley-abc commit revision")

# --- Core synthesizer library ---
add_library(neo_core
    src/ir/sigspec.cpp
    src/ir/cell.cpp
    src/ir/module.cpp
    src/ir/printer.cpp
    src/ir/verifier.cpp
    src/passes/pass.cpp
    src/passes/flatten.cpp
    src/passes/proc_lower.cpp
    src/passes/opt_clean.cpp
    src/passes/bitblast.cpp
    src/passes/extract_fa.cpp
    src/passes/aig_opt.cpp
    src/passes/techmap.cpp
    src/passes/hfn_buffer.cpp
    src/passes/timing_opt.cpp
    src/aig/aig.cpp
    src/aig/cuts.cpp
    src/aig/aig_opt.cpp
    src/dw/arith_ip.cpp
    src/tech/liberty.cpp
    src/tech/abc_bridge.cpp
    src/sta/sdc.cpp
    src/sta/sta.cpp
    src/sta/incremental_sta.cpp
    src/tcl/tcl_shell.cpp
    src/gui/gui_server.cpp
    src/backend/verilog_writer.cpp
    src/frontend/slang_frontend.cpp
    src/formal/sat_solver.cpp
    src/formal/cec.cpp
    src/formal/smt2_writer.cpp
    src/formal/guidance.cpp
)

target_include_directories(neo_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# --- Embedded Tcl interpreter (Synopsys DC / SDC script support) ---
# Avoid find_package(TCL REQUIRED), which pulls in Tk (tk-dev) on Linux even
# for headless CLI builds; check TCL_INCLUDE_PATH / TCL_LIBRARY directly.
find_package(TCL QUIET)
if (NOT TCL_INCLUDE_PATH)
    find_path(TCL_INCLUDE_PATH NAMES tcl.h PATH_SUFFIXES tcl tcl8.6 tcl8.5)
endif()
if (NOT TCL_LIBRARY)
    find_library(TCL_LIBRARY NAMES tcl tcl8.6 tcl8.5)
endif()
if (NOT TCL_INCLUDE_PATH OR NOT TCL_LIBRARY)
    message(FATAL_ERROR "Tcl development headers/library not found (e.g. install tcl-dev).")
endif()
find_package(Threads REQUIRED)
target_include_directories(neo_core PRIVATE ${TCL_INCLUDE_PATH})
target_link_libraries(neo_core PRIVATE ${TCL_LIBRARY} Threads::Threads)
target_compile_definitions(neo_core PRIVATE
    NEO_GUI_HTML_PATH="${CMAKE_CURRENT_SOURCE_DIR}/gui/index.html"
)

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(neo_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

if (NEO_ENABLE_SLANG)
    include(FetchContent)
    set(SLANG_INCLUDE_TESTS OFF CACHE BOOL "" FORCE)
    set(SLANG_INCLUDE_TOOLS OFF CACHE BOOL "" FORCE)
    set(SLANG_INCLUDE_DOCS  OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slang
        GIT_REPOSITORY https://github.com/MikePopoloski/slang.git
        GIT_TAG        ${NEO_SLANG_TAG}
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(slang)
    target_link_libraries(neo_core PRIVATE slang::slang)
    target_compile_definitions(neo_core PRIVATE NEO_HAS_SLANG=1)
endif()

if (NEO_ENABLE_ABC)
    target_compile_definitions(neo_core PRIVATE
        NEO_DEFAULT_ABC_BIN="${CMAKE_BINARY_DIR}/neo-abc"
    )
    if (NEO_FETCH_ABC)
        include(ExternalProject)
        include(ProcessorCount)
        ProcessorCount(NEO_ABC_JOBS)
        if (NOT NEO_ABC_JOBS OR NEO_ABC_JOBS LESS 1)
            set(NEO_ABC_JOBS 4)
        endif()
        ExternalProject_Add(neo_abc_build
            URL "https://github.com/berkeley-abc/abc/archive/${NEO_ABC_REV}.tar.gz"
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            PREFIX "${CMAKE_BINARY_DIR}/_deps/abc"
            PATCH_COMMAND sed -i.bak "s|ARCHFLAGS_EXE=\\\${CMAKE_CURRENT_BINARY_DIR}/abc_arch_flags_program.exe|ARCHFLAGS_EXE=./abc_arch_flags_program.exe|" CMakeLists.txt
            CMAKE_GENERATOR "${CMAKE_GENERATOR}"
            CMAKE_ARGS
                -DCMAKE_BUILD_TYPE=Release
                -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>
                -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
                -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
                -DREADLINE_FOUND=FALSE
                -DABC_SKIP_TESTS=ON
                -DABC_USE_SLANG=OFF
            BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --target abc --parallel ${NEO_ABC_JOBS}
            INSTALL_COMMAND ${CMAKE_COMMAND} -E copy_if_different
                <BINARY_DIR>/abc${CMAKE_EXECUTABLE_SUFFIX}
                "${CMAKE_BINARY_DIR}/neo-abc${CMAKE_EXECUTABLE_SUFFIX}"
            BUILD_BYPRODUCTS "${CMAKE_BINARY_DIR}/neo-abc${CMAKE_EXECUTABLE_SUFFIX}"
        )
    endif()
endif()

# --- CLI driver ---
add_executable(neo src/main.cpp)
target_link_libraries(neo PRIVATE neo_core)
if (NEO_ENABLE_ABC AND NEO_FETCH_ABC)
    add_dependencies(neo neo_abc_build)
endif()

# --- Tests ---
if (NEO_BUILD_TESTS)
    enable_testing()
    add_executable(neo_tests
        tests/test_main.cpp
        tests/test_ir.cpp
        tests/test_passes.cpp
        tests/test_formal.cpp
        tests/test_aig.cpp
        tests/test_asic.cpp
        tests/test_tcl.cpp
    )
    target_link_libraries(neo_tests PRIVATE neo_core)
    if (NEO_ENABLE_ABC AND NEO_FETCH_ABC)
        add_dependencies(neo_tests neo_abc_build)
    endif()
    target_include_directories(neo_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_definitions(neo_tests PRIVATE
        NEO_LIBS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/libs"
    )
    if (NEO_ENABLE_SLANG)
        target_compile_definitions(neo_tests PRIVATE
            NEO_HAS_SLANG=1
            NEO_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        )
    endif()
    add_test(NAME neo_tests COMMAND neo_tests)
endif()
