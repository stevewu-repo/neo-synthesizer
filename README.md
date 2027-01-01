# Neo Synthesizer

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)

**Neo Synthesizer** is an experimental RTL-to-ASIC standard-cell synthesizer **vibe-coded with Gemini**, with a Synopsys Design Compiler–compatible Tcl shell, SystemVerilog frontend (`slang`), word-level datapath synthesis, ABC structural technology mapping, built-in NLDM Static Timing Analysis (STA), slew- and load-aware timing/area optimization, and formal verification (SVF guidance + built-in SAT CEC).

Neo is designed to synthesize real-world, industrial-scale SoCs — from 10k-cell RISC-V cores to ~286k-cell deep learning accelerators — in minutes on a single core while closing timing and matching commercial synthesis QoR under **Synopsys PrimeTime** and **Synopsys Formality** signoff.

---

## Key Capabilities

- $\color{#2F81F7}{\textsf{\textbf{SystemVerilog / Verilog Frontend (slang)}}}$: Full elaboration of parameterized SystemVerilog hierarchies, packages, structs, unpacked arrays, generate loops, and SRAM/IP blackbox macros.
- $\color{#2F81F7}{\textsf{\textbf{Synopsys DC-Compatible Tcl Shell}}}$: Supports standard synthesis flows (`analyze`, `elaborate`, `link`, `uniquify`, `create_clock`, `set_input_delay`, `set_output_delay`, `set_driving_cell`, `set_load`, `set_false_path`, `set_multicycle_path`, `set_dont_use`, `compile_ultra -gate_clock`, `write -format verilog`, `write_sdc`, `set_svf`, `report_qor`, `report_area`, `report_timing`, `check_design`, `start_gui`, `stop_gui`).
- $\color{#2F81F7}{\textsf{\textbf{Word-Level and Datapath Optimization}}}$ (`DP_OP`):
  - Automatic **Radix-4 Booth** + timing-aware **Dadda/Wallace CSA** multiplier/MAC trees and multi-multiplier CSA fusion (`a*b + c*d + ...`).
  - Timing-driven adder architecture selection (**Ripple-Carry / Brent-Kung / Kogge-Stone**), carry-save extraction, mux-tree restructuring, bit-level COI sweeping, and register/ICG clock-gating inference.
- $\color{#2F81F7}{\textsf{\textbf{Liberty (.lib) NLDM Engine and ABC Technology Mapping}}}$:
  - Full NLDM 2D delay/slew lookup tables, multi-Vt library support, multi-corner capacitance/transition limits, wire-load modeling, and Liberty macro linking.
  - Adaptive Pareto `.genlib` generation (`&dch` / `&synch2` / `&nf`), dual-snapshot timing/area selection, and closed-loop critical-window remapping via ABC.
- $\color{#2F81F7}{\textsf{\textbf{Built-In NLDM STA and Post-Map Optimization}}}$:
  - Exact pin-level arrival/required/slew/slack propagation, clock-gating checks, async recovery/removal, and DRC (`max_transition`, `max_capacitance`) enforcement.
  - Multi-phase timing/area optimization: high-fanout net buffering (`hfn_buffer`), multi-path gate cloning, area-aware gate sizing & Vt swapping, closed-loop critical-window NLDM remapping, and guarded relative-slack area/HVT recovery.
- $\color{#2F81F7}{\textsf{\textbf{Formal Equivalence Ready}}}$:
  - Built-in SAT-based combinational equivalence checker (`neo equiv`) and SMT-LIB2 export.
  - Emits **Synopsys Formality SVF** guidance (`guide_reg_merging`, `guide_reg_constant`, `guide_inv_push`, `guide_multiplier`, `guide_datapath`, `guide_boundary`) plus automatic cut-point scripts for fast full-chip formal signoff.

---

## Architecture

```text
SystemVerilog / Verilog RTL + SDC Constraints + Liberty (.lib)
   │
   ▼  Frontend (slang)
Neo RTL IR  (Design / Module / Wire / Cell / SigSpec / Process)
   │
   ├─► proc_lower     (always_comb / always_ff / latches -> $mux, $dff, $adff, ICG)
   ├─► opt_clean      (word-level constant folding, COI sweep, mux/reg/ICG opt)
   ├─► arith_ip       (Radix-4 Booth, timing-aware Dadda CSA, DP_OP fusion, Kogge-Stone/BK/RCA)
   ├─► bitblast       (word-level IR -> 1-bit structural netlist + FA/HA preservation)
   ├─► aig_opt & ABC  (AIG rewriting, Pareto .genlib, timing/area technology mapping)
   ├─► hfn_buffer     (slew-driven high-fanout buffering & fanout tree splitting)
   ├─► timing_opt     (NLDM STA, sizing, cloning, critical-window remapping, area/HVT recovery)
   │
   ▼  Backend
Gate-Level Verilog (.v) + SDC (.sdc) + Formality SVF (.svf) + QoR/Timing/Area Reports
```

---

## Results on Large Designs

All results below were verified independently with **Synopsys PrimeTime (`O-2018.06-SP1`)** for timing/area signoff and **Synopsys Formality** for RTL-to-gate equivalence. All Neo runtimes are measured **single-threaded on an Apple Mac mini (M4)**.

### 1. Large SoC & Datapath Signoff Benchmarks (PrimeTime & Formality)

#### Timing & Formal Signoff

| Benchmark | PDK & Target | Neo Path / WNS (Viol) | DC Path / WNS (Viol) | Timing vs. DC | Neo Runtime (Mac mini M4, 1-thread) | Formality |
|---|---|---:|---:|---|---:|---|
| **NVIDIA `NV_nvdla` (`nv_small`)** | Nangate 45nm @ **450 MHz** (`2.22 ns`) | **`2.03 ns` / `+0.01 ns` (`0`)** | `2.03 ns` / `0.00 ns` (`0`) | **Matches DC (`+10 ps` WNS)** | `~6m` | Verification SUCCEEDED |
| **CORE-V Wally RV64GC SoC** | 28nm HVT\* @ **250 MHz** (`4.00 ns`) | **`3.61 ns` / `+0.25 ns` (`0`)** | `3.86 ns` / `0.00 ns` (`0`) | **Neo `250 ps` faster** | `4m 31s` | Verification SUCCEEDED |
| **XiangShan 64×64 `ArrayMultiplier`** | 28nm multi-Vt\* @ **1.30 GHz** (`0.769 ns`) | **`0.60 ns` / `+0.04 ns` (`0`)** | `0.66 ns` / `0.00 ns` (`0`) | **Neo `60 ps` faster** | `3.81 s` | Verification SUCCEEDED |

#### Area & Cell Count

| Benchmark | PDK | Size (Cells / Macros) | Neo Total Area | DC Total Area | Area vs. DC |
|---|---|---:|---:|---:|---:|
| **NVIDIA `NV_nvdla` (`nv_small`)** | Nangate 45nm | ~285.7k cells, 110 SRAMs | `1,975,400 µm²` | `1,927,379 µm²` | `+2.49%` |
| **CORE-V Wally RV64GC SoC** | 28nm HVT\* | ~188.8k cells, 80 SRAMs | `1,094,105 µm²` | `1,062,315 µm²` | `+2.99%` |
| **XiangShan 64×64 `ArrayMultiplier`** | 28nm multi-Vt\* | ~10.6k cells | **`14,433 µm²`** | `14,734 µm²` | **`-2.04%`** |

*\*Note: Proprietary 28nm foundry libraries are **not** included in this repository. The open-source Nangate 45nm (+ FakeRAM45) PDK is bundled under `pdk/nangate45/` so all benchmarks can be reproduced directly out of the box. Final post-synthesis gate-level netlists and Neo internal STA reports (`qor.rpt`, `area.rpt`, `timing_setup.rpt`) for all three signoff designs (with anonymized `SC28_*`/`SRAM28_*` cell names for the 28nm runs) are available under [`results/`](results/README.md). Note that Neo's built-in STA is slightly more conservative than Synopsys PrimeTime signoff (e.g., `-22.84 ps` internal STA vs. `+0.01 ns` PrimeTime WNS on the exact same `NV_nvdla` netlist).*

### 2. Reproducible Open-Source Nangate 45nm Quick Benchmarks (Bundled in Repo)

| Benchmark | Script | Target | Neo Result (Mac mini M4, single-threaded) |
|---|---|---:|---|
| **NVIDIA `NV_nvdla` (`nv_small`)** | [`benchmarks/nvdla_nv_small/run_nv_small_450.tcl`](benchmarks/nvdla_nv_small/run_nv_small_450.tcl) | 450 MHz (`2.22 ns`) | `285,733` cells, `110` FakeRAM45 macros, `1,975,400 µm²`, `2.03 ns` PT (`+0.01 ns`, `0` viol) in `~6m` |
| **XiangShan 64×64 `ArrayMultiplier`** | [`benchmarks/array_multiplier/run_array_mult_ng45.tcl`](benchmarks/array_multiplier/run_array_mult_ng45.tcl) | 500 MHz (`2.00 ns`) | `1.45 ns` path (`+0.20 ns` WNS, `0` viol, MET) in `~2 s` |
| **CORE-V Wally RV64GC SoC** | [`benchmarks/wally_rv64gc/run_wally_ng45.tcl`](benchmarks/wally_rv64gc/run_wally_ng45.tcl) | 200 MHz (`5.00 ns`) | `1,290` elaborated modules, FakeRAM45 caches & 256 KB on-chip SRAM |

### 3. 40-Design SystemVerilog Benchmark Suite (`benchmarks/suite40/`)

Across 40 diverse datapath, DSP, cryptography, floating-point, memory, and control designs (`suite_a` + `suite_b`: 64-bit barrel ALU, 32×32 MAC, 4-lane dot product, 8-tap FIR, CORDIC, Ethernet CRC-32, AES S-box/MixColumns, SHA-256, 8×8 crossbar, CAM, FP16 MAC, Radix-4 divider, bitonic sort, BF16 dot4, FFT butterfly, ChaCha20, Keccak-f[400], GF(2⁸), RISC-V CLMUL, Viterbi ACS, IIR biquad, LZ77, Huffman, IPv4 LPM TCAM, OoO scoreboard, FP32 add/sub, BLAKE2s, NoC router, etc.) under tight commercial 28nm PrimeTime signoff:

| Metric (All 40 Designs vs. Synopsys DC) | Result |
|---|---:|
| **Matching / Beating DC Timing** | **30 / 40** (`29 / 40` with `0` setup violations) |
| **Critical Path vs. DC (Geomean / Median)** | **`+0.2%`** (`1.002×`) / **`-4.5%`** (`-35 ps`) |
| **Cell Area vs. DC (Geomean / Summed Total)** | **`+35.4%`** (`1.354×`) / **`+39.2%`** (`117,335` vs. `84,286 µm²`) |
| **Runtime (Mac mini M4, single-threaded)** | **`~1–4 s`** per design |

All 40 RTL designs are included with a portable Nangate45 parallel runner: `python3 benchmarks/suite40/run_suite40_ng45.py`.

### 4. Synthesis Flow & Algorithms

For a stage-by-stage walkthrough of Neo’s synthesis algorithms — from `slang` RTL elaboration and `DP_OP` Booth/CSA datapath fusion to Pareto `.genlib` ABC mapping, NLDM STA, closed-loop critical-window remapping, and Formality SVF generation — see **[`docs/ALGORITHMS.md`](docs/ALGORITHMS.md)**.

---

## Build & Test

Requires a C++ compiler (`clang++` or `g++`), `cmake >= 3.24`, `ninja` (or `make`), and Tcl development headers. Both **`slang` (`v8.0`)** and **`berkeley-abc` (`build/neo-abc`)** are automatically downloaded and built by CMake:

```bash
cmake -B build -G Ninja
cmake --build build -j
ctest --test-dir build --output-on-failure
```

*(To reuse an existing `abc` / `yosys-abc` binary on `$PATH` or `$NEO_ABC_BIN` instead of building ABC, pass `-DNEO_FETCH_ABC=OFF`.)*

The unit & integration test suite (`neo_tests`) runs **65 test suites (0 failures)** covering IR, RTL lowering, word-level optimizations, datapath/CSA synthesis, Liberty NLDM parsing, STA/SDC (including `write_sdc`/`read_sdc` round-trip), ABC mapping, timing/area optimization, Tcl shell flows, `start_gui` WebGL2 HTTP endpoints, and SAT formal equivalence.

---

## Quick Start

### 1. Run Included Large Benchmarks (from Repository Root)

```bash
# NVIDIA NVDLA nv_small (~286k cells, 110 SRAM macros) @ 450 MHz on Nangate 45nm
./build/neo -f benchmarks/nvdla_nv_small/run_nv_small_450.tcl

# CORE-V Wally RV64GC SoC Core on Nangate 45nm + FakeRAM45
./build/neo -f benchmarks/wally_rv64gc/run_wally_ng45.tcl

# XiangShan 64-bit Pipelined ArrayMultiplier on Nangate 45nm
./build/neo -f benchmarks/array_multiplier/run_array_mult_ng45.tcl

# All 40 SystemVerilog Suite40 designs in parallel on Nangate 45nm
python3 benchmarks/suite40/run_suite40_ng45.py --jobs 4
```

See [`benchmarks/README.md`](benchmarks/README.md) for full details on all included PDKs and benchmarks.

### 2. Direct CLI Commands

```bash
# Synthesize SystemVerilog to ASIC standard cells with STA report & built-in SAT CEC proof
./build/neo synth tests/fixtures/counter.sv \
    --liberty pdk/nangate45/lib/NangateOpenCellLibrary_typical.lib \
    --clock-period 1.0 --stat --verify -o counter_asic.v

# Launch interactive DC-compatible Tcl shell (run `start_gui` inside to open the WebGL2 browser GUI)
./build/neo

# Synthesize ArrayMultiplier and launch the GPU-accelerated WebGL2 GUI in your browser
./build/neo -f <(sed 's/^exit/start_gui -wait/' benchmarks/array_multiplier/run_array_mult_ng45.tcl)

# Formally check equivalence between two SystemVerilog implementations
./build/neo equiv tests/fixtures/counter.sv tests/fixtures/counter_ternary.sv
```

---

## Repository Structure

```text
.
├── docs/                # Introductory algorithms & synthesis flow guide (ALGORITHMS.md)
├── gui/                 # WebGL2 GPU-accelerated HTML schematic & timing explorer (`start_gui`)
├── include/neo/         # C++ headers (IR, frontend, passes, dw/arith_ip, tech/liberty, sta, formal, tcl)
├── src/                 # Implementation (~32k LOC C++)
├── tests/               # 65 unit, ASIC synthesis, STA/SDC, Tcl/GUI, and formal SAT tests
├── pdk/                 # Bundled open-source PDK
│   └── nangate45/       # FreePDK45 Liberty, LEF, and FakeRAM45 SRAM macros
├── results/             # Final gate-level netlists & reports (NV_nvdla, Wally, ArrayMultiplier)
└── benchmarks/          # Bundled open-source RTL testcases & portable runner scripts
    ├── nvdla_nv_small/  # NVIDIA NVDLA nv_small (~286k cells)
    ├── wally_rv64gc/    # CORE-V Wally RV64GC SoC Core
    ├── array_multiplier/# XiangShan 64x64 pipelined ArrayMultiplier
    └── suite40/         # 40-design SystemVerilog benchmark suite
```

---

## License & Third-Party Notices

Neo Synthesizer (`include/`, `src/`, `tests/`, `CMakeLists.txt`, and Neo benchmark runner scripts) is licensed under the **Apache License, Version 2.0** — see [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE) for details.

- **Build / runtime dependencies** (not vendored in this repository): [`slang`](https://github.com/MikePopoloski/slang) (MIT), [`berkeley-abc`](https://github.com/berkeley-abc/abc) (MIT-style), and Tcl (BSD-style).
- **Bundled open-source PDKs & benchmarks** under `pdk/` and `benchmarks/` retain their respective upstream licenses (Nangate45 Open Cell Library License, Apache-2.0, BSD-3-Clause, NVIDIA Open NVDLA License, Apache-2.0 WITH SHL-2.1, and MulanPSL-2.0); see [`NOTICE`](NOTICE) for full attributions.
