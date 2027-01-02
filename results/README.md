# Final Synthesized Netlists & Reports

This directory contains the final post-synthesis gate-level Verilog netlists and Neo QoR/area/timing reports for the three large signoff benchmarks reported in [`README.md`](../README.md).

| Design | PDK & Target | Netlist | SVF / Cut-Points & Reports |
|---|---|---|---|
| **NVIDIA `NV_nvdla` (`nv_small`)** | Nangate 45nm @ 450 MHz (`2.22 ns`) | [`nv_small_ng45_450.v.gz`](nvdla_nv_small_ng45_450/nv_small_ng45_450.v.gz) (`4.0 MB`, `gunzip` to `52 MB`) | **[Formality Guide](nvdla_nv_small_ng45_450/README.md)** · [`nv_small_ng45_450.svf.gz`](nvdla_nv_small_ng45_450/nv_small_ng45_450.svf.gz), [`nv_small_ng45_450.svf.cuts.tcl`](nvdla_nv_small_ng45_450/nv_small_ng45_450.svf.cuts.tcl), [`nv_small_ng45_450.sdc`](nvdla_nv_small_ng45_450/nv_small_ng45_450.sdc), [`qor.rpt`](nvdla_nv_small_ng45_450/qor.rpt) |
| **CORE-V Wally RV64GC SoC** | 28nm HVT\* @ 250 MHz (`4.00 ns`) | [`wally_rv64gc_28nm_hvt.v.gz`](wally_rv64gc_28nm_hvt/wally_rv64gc_28nm_hvt.v.gz) (`2.7 MB`, `gunzip` to `30 MB`) | [`wally_rv64gc_28nm_hvt.svf.gz`](wally_rv64gc_28nm_hvt/wally_rv64gc_28nm_hvt.svf.gz), [`qor.rpt`](wally_rv64gc_28nm_hvt/qor.rpt), [`area.rpt`](wally_rv64gc_28nm_hvt/area.rpt), [`timing_setup.rpt`](wally_rv64gc_28nm_hvt/timing_setup.rpt) |
| **XiangShan 64×64 `ArrayMultiplier`** | 28nm multi-Vt\* @ 1.30 GHz (`0.769 ns`) | [`array_multiplier_28nm.v`](array_multiplier_28nm/array_multiplier_28nm.v) (`1.5 MB`) | [`qor.rpt`](array_multiplier_28nm/qor.rpt), [`area.rpt`](array_multiplier_28nm/area.rpt), [`timing_setup.rpt`](array_multiplier_28nm/timing_setup.rpt) |

> **\*Note on 28nm Cell-Name Anonymization:** Standard-cell and SRAM macro type names in the 28nm Wally and ArrayMultiplier netlists (and timing reports) have been anonymized (`SC28_<func><drive>_<vt>`, `SRAM28_1P_*`) to remove proprietary foundry library identifiers for open-source distribution. The logic structure, connectivity, cell counts, and hierarchy are identical to the PrimeTime / Formality signoff netlists (see the header comment inside each `.v` file).
>
> **Note on Wally RV64GC Formality 2018.06 Compatibility:** Synopsys Formality `O-2018.06-SP1` does not parse struct-parameter fields inside `$clog2(P.<field>)` (`FMR_VLOG-133`) or width casts `P.XLEN'(...)` (`FMR_VLOG-481`). The bundled Wally RTL under [`benchmarks/wally_rv64gc/hdl/`](../benchmarks/wally_rv64gc/hdl/) replaces those two constructs with bit-for-bit equivalent IEEE 1800 SystemVerilog (`cvw::_fm_clog2(...)` in `cvw.sv` and `localparam int _FM_XLEN = P.XLEN;` in `amoread.sv`) so Formality can run direct RTL-to-gate equivalence directly on the repository RTL.
>
> **Note on Internal STA (`qor.rpt`) vs. PrimeTime Signoff:** The bundled `qor.rpt` and `timing_setup.rpt` files are generated directly by Neo’s built-in NLDM STA engine. Because Neo’s internal wire-load/slew model is slightly more conservative than Synopsys PrimeTime, minor slack offsets exist between Neo’s internal `qor.rpt` (e.g., `2.09 ns` / `-22.84 ps` across 6 paths on `NV_nvdla`) and external PrimeTime signoff on the exact same netlist (`2.03 ns` / `+0.01 ns` WNS, `0` setup violations, `0` `max_transition` violations). Independent verification can be reproduced directly on `nv_small_ng45_450.v.gz` + `nv_small_ng45_450.sdc` with `pdk/nangate45/` using PrimeTime or OpenSTA.

To inspect the compressed netlists:
```bash
gunzip -k results/nvdla_nv_small_ng45_450/nv_small_ng45_450.v.gz
gunzip -k results/wally_rv64gc_28nm_hvt/wally_rv64gc_28nm_hvt.v.gz
```
