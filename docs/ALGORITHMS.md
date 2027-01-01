# Neo Synthesizer — Algorithms, Tools & Synthesis Flow

## Synthesis Flow

```text
SystemVerilog RTL + SDC + Liberty (.lib)
   │
   ├─ 1. Elaboration & RTL IR             (slang → word-level IR)
   ├─ 2. Process Lowering & ICG           (mux/FF lowering + clock-gating extraction)
   ├─ 3. Word- & Bit-Level Optimization   (constant folding, bit-level COI sweep, reg opt)
   ├─ 4. Datapath Synthesis (DP_OP)       (Radix-4 Booth, Dadda CSA fusion, prefix adders)
   ├─ 5. AIG Opt & Technology Mapping     (Pareto .genlib + berkeley-abc)
   ├─ 6. High-Fanout Buffering (HFN)      (slew/load buffer trees & critical fanout splitting)
   ├─ 7. NLDM STA & Timing/Area Closure   (pin swap, sizing/Vt, cloning, Phase 1D remap, area recovery)
   └─ 8. Output & Formal Guidance         (gate Verilog, SDC, Formality SVF, SAT CEC)
```

---

## External Tools & Built-In Engines

| Component | Role |
|---|---|
| **[`slang`](https://github.com/MikePopoloski/slang)** (`v8.0`) | SystemVerilog / Verilog parsing and full hierarchical elaboration (auto-fetched via CMake). |
| **[`berkeley-abc`](https://github.com/berkeley-abc/abc)** (`neo-abc`) | AIG structural choice generation (`&dch` / `&synch2`) and delay/area technology mapping (`&nf`) (auto-fetched via CMake). |
| **Tcl** | Synopsys DC–compatible script and SDC command shell ([`src/tcl/tcl_shell.cpp`](../src/tcl/tcl_shell.cpp)). |
| **Neo Built-In C++ Engines** | Word-level RTL IR ([`include/neo/ir/`](../include/neo/ir/)), `DP_OP` arithmetic IP generator, Liberty 2D NLDM parser, static timing analyzer (STA), post-map optimizer, SVF guidance writer, and CDCL SAT equivalence checker. |

---

## Algorithms by Stage

### 1. Frontend & Word-Level IR ([`src/frontend/slang_frontend.cpp`](../src/frontend/slang_frontend.cpp))
- Lowers elaborated `slang` ASTs into a hierarchical word-level IR (`Module`, `Wire`, `SigSpec`, `Cell`, `Process`).
- Preserves unresolved instances matching `link_library` cells (e.g., SRAMs) as timing-characterized blackbox macros.

### 2. Process Lowering & Clock-Gating ([`src/passes/proc_lower.cpp`](../src/passes/proc_lower.cpp))
- Lowers `always_comb`/`always_ff`/`always_latch` decision trees to `$mux`/`$pmux` and `$dff`/`$adff` cells.
- Factors common enable conditions across register banks (including recursive mux trees) into Liberty Integrated Clock Gating (ICG) cells under `compile_ultra -gate_clock`.

### 3. Structural Cleanup & Sequential Optimization ([`src/passes/opt_clean.cpp`](../src/passes/opt_clean.cpp))
- Performs constant folding, algebraic identity simplification, and alias propagation.
- Runs bit-granular Cone-of-Influence (COI) dead-logic sweeping from primary outputs and macro inputs.
- Merges equivalent flip-flops and pushes phase inversions across registers while recording SVF guidance.

### 4. Datapath & Arithmetic IP ([`src/dw/arith_ip.cpp`](../src/dw/arith_ip.cpp), [`src/passes/bitblast.cpp`](../src/passes/bitblast.cpp), [`src/passes/extract_fa.cpp`](../src/passes/extract_fa.cpp))
- **Multipliers & `DP_OP` Fusion:** Radix-4 Modified Booth recoding + fused Dadda Carry-Save Adder (CSA) trees combining multiple multipliers and additive terms before a single final Carry-Propagate Adder (CPA).
- **Timing-Aware CSA Reduction:** Topological RTL arrival-depth leaf sorting, carry-before-sum pin ordering, Liberty `FA`/`HA` preservation, and final-stage boundary dissolution on critical CSAs.
- **Adaptive Prefix Adders:** Two-pass selection across Ripple-Carry, Brent-Kung, Han-Carlson, and Kogge-Stone adders (promoting tight/violating chains `< +0.10 ns` to minimum-depth Kogge-Stone).

### 5. Liberty NLDM & Adaptive ABC Mapping ([`src/tech/liberty.cpp`](../src/tech/liberty.cpp), [`src/tech/abc_bridge.cpp`](../src/tech/abc_bridge.cpp), [`src/passes/techmap.cpp`](../src/passes/techmap.cpp))
- Parses full 2D NLDM delay/slew LUTs, multi-Vt footprints, wire-load models, and `max_transition`/`max_capacitance` limits.
- Generates a wire-load-calibrated Pareto-pruned `.genlib` per NPN function class (plus a slew-penalized `fast_cells_only` mode at `<= 1.95×` reference 2-input delay for critical remapping).
- Adaptively selects `&synch2 -f` (deep AIGs `> 100` levels) vs. `&dch -f`, followed by `&nf` and dual-snapshot (timing vs. area) selection.

### 6. Built-In 2D NLDM STA ([`src/sta/sta.cpp`](../src/sta/sta.cpp), [`src/sta/sdc.cpp`](../src/sta/sdc.cpp))
- Bilinear 2D `(input_slew, output_load)` LUT interpolation with wire-load RC Elmore delay.
- Topological rise/fall arrival, required, slew, and slack propagation with setup, hold, clock-gating, async recovery/removal, `set_false_path`, `set_multicycle_path`, and electrical DRC checks.

### 7. Post-Map Timing Closure & Area Recovery ([`src/passes/hfn_buffer.cpp`](../src/passes/hfn_buffer.cpp), [`src/passes/timing_opt.cpp`](../src/passes/timing_opt.cpp))
- **Phase 0 / 0.5:** Slew-driven high-fanout net buffering (`hfn_buffer`) with critical-sink isolation, plus zero-area arrival-aware symmetric pin swapping.
- **Phase 1A–1C:** Area-aware drive-strength sizing and multi-Vt swapping (using resistive-shielding predecessor `R_drv` weighting), DRC `max_transition` repair, $O(\text{fanout})$ multi-path gate cloning (with half-drive split fallback), redundant buffer collapse, and greedy critical-path polish.
- **Phase 1D (Closed-Loop Critical-Window Remapping):** Extracts a convex, cycle-free combinational sub-DAG around violating paths, re-maps it via ABC with `fast_cells_only` `.genlib`, and commits only upon exact NLDM STA improvement.
- **Phase 2 / 2A.5 (Area & HVT Recovery):** Slack-banded downsizing and HVT restoration guarded by exact NLDM STA and a `0.90×` `max_transition`/`max_capacitance` DRC margin.

### 8. Formal Verification & SVF Guidance ([`src/formal/guidance.cpp`](../src/formal/guidance.cpp), [`src/formal/cec.cpp`](../src/formal/cec.cpp), [`src/formal/sat_solver.cpp`](../src/formal/sat_solver.cpp), [`src/formal/smt2_writer.cpp`](../src/formal/smt2_writer.cpp))
- Emits **Synopsys Formality SVF** records (`guide_reg_merging`, `guide_reg_constant`, `guide_inv_push`, `guide_multiplier`, `guide_datapath`, `guide_boundary`) and automated cut-point scripts (`*.svf.cuts.tcl`).
- Includes a built-in Tseitin XOR-miter **CDCL SAT equivalence checker** (`neo equiv`) and SMT-LIB2 exporter (`--emit-smt2`).
