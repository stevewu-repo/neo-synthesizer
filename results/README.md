# Final Synthesized Netlists & Reports

This directory contains the final post-synthesis gate-level Verilog netlists and Neo QoR/area/timing reports for the three large signoff benchmarks reported in [`README.md`](../README.md).

| Design | PDK & Target | Netlist | Reports |
|---|---|---|---|
| **NVIDIA `NV_nvdla` (`nv_small`)** | Nangate 45nm @ 450 MHz (`2.22 ns`) | [`nv_small_ng45_450.v.gz`](nvdla_nv_small_ng45_450/nv_small_ng45_450.v.gz) (`4.0 MB`, `gunzip` to `52 MB`) | [`qor.rpt`](nvdla_nv_small_ng45_450/qor.rpt), [`area.rpt`](nvdla_nv_small_ng45_450/area.rpt), [`timing_setup.rpt`](nvdla_nv_small_ng45_450/timing_setup.rpt), [`nv_small_ng45_450.sdc`](nvdla_nv_small_ng45_450/nv_small_ng45_450.sdc) |
| **CORE-V Wally RV64GC SoC** | 28nm HVT\* @ 250 MHz (`4.00 ns`) | [`wally_rv64gc_28nm_hvt.v.gz`](wally_rv64gc_28nm_hvt/wally_rv64gc_28nm_hvt.v.gz) (`2.7 MB`, `gunzip` to `30 MB`) | [`qor.rpt`](wally_rv64gc_28nm_hvt/qor.rpt), [`area.rpt`](wally_rv64gc_28nm_hvt/area.rpt), [`timing_setup.rpt`](wally_rv64gc_28nm_hvt/timing_setup.rpt) |
| **XiangShan 64×64 `ArrayMultiplier`** | 28nm multi-Vt\* @ 1.30 GHz (`0.769 ns`) | [`array_multiplier_28nm.v`](array_multiplier_28nm/array_multiplier_28nm.v) (`1.5 MB`) | [`qor.rpt`](array_multiplier_28nm/qor.rpt), [`area.rpt`](array_multiplier_28nm/area.rpt), [`timing_setup.rpt`](array_multiplier_28nm/timing_setup.rpt) |

> **\*Note on 28nm Cell-Name Anonymization:** Standard-cell and SRAM macro type names in the 28nm Wally and ArrayMultiplier netlists (and timing reports) have been anonymized (`SC28_<func><drive>_<vt>`, `SRAM28_1P_*`) to remove proprietary foundry library identifiers for open-source distribution. The logic structure, connectivity, cell counts, and hierarchy are identical to the PrimeTime / Formality signoff netlists (see the header comment inside each `.v` file).

To inspect the compressed netlists:
```bash
gunzip -k results/nvdla_nv_small_ng45_450/nv_small_ng45_450.v.gz
gunzip -k results/wally_rv64gc_28nm_hvt/wally_rv64gc_28nm_hvt.v.gz
```
