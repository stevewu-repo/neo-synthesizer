# Benchmarks & Open-Source PDKs

This repository bundles open-source standard-cell PDKs (`pdk/`) and large open-source RTL testcases (`benchmarks/`) so you can reproduce Neo Synthesizer results directly from the repository root with `./build/neo`.

> **Note:** Only open-source PDKs and open-source RTL are included. No proprietary foundry libraries are stored in this repository.

## Included Open-Source PDKs (`pdk/`)

| PDK | Node | Contents |
|---|---|---|
| `pdk/nangate45/` | FreePDK45 (45nm) | `NangateOpenCellLibrary_typical.lib`, tech/macro `.lef`, OpenROAD FakeRAM45 `.lib`/`.lef`, 20 NVDLA `fakeram45_*_1r1w` SRAM macros (`.lib`/`.lef`/`.v`), RC scripts |

## Included Benchmarks (`benchmarks/`)

All runner scripts use portable relative paths and are executed from the **repository root**:

### 1. NVIDIA NVDLA `nv_small` (~286k cells, 110 SRAM macros)
```bash
./build/neo -f benchmarks/nvdla_nv_small/run_nv_small_333.tcl   # 333 MHz (3.00 ns) on Nangate45
./build/neo -f benchmarks/nvdla_nv_small/run_nv_small_450.tcl   # 450 MHz (2.22 ns) on Nangate45
./build/neo -f benchmarks/nvdla_nv_small/run_nv_small_600.tcl   # 600 MHz (1.67 ns) stretch target
```
For running **Synopsys Formality** equivalence verification on `NV_nvdla` using Neo’s SVF (`nv_small_ng45_450.svf.gz`) and arithmetic cut-point script (`nv_small_ng45_450.svf.cuts.tcl`), see [`results/nvdla_nv_small_ng45_450/README.md`](../results/nvdla_nv_small_ng45_450/README.md).

### 2. CORE-V Wally RV64GC SoC Core (with FakeRAM45 caches & 256 KB on-chip SRAM)
```bash
./build/neo -f benchmarks/wally_rv64gc/run_wally_ng45.tcl       # 200 MHz (5.00 ns) on Nangate45
```
> **Note on Formality 2018.06 RTL Compatibility:** Synopsys Formality `O-2018.06-SP1` rejects two SystemVerilog-2012 struct-parameter constructs in upstream Wally RTL (`$clog2(P.<field>)` → `FMR_VLOG-133`, and `P.XLEN'(...)` width casts in `amoread.sv` → `FMR_VLOG-481`), even though Neo (`slang`) and Design Compiler accept them directly. To enable direct RTL-to-gate Formality verification out of the box, `benchmarks/wally_rv64gc/hdl/` replaces those two constructs with semantically identical IEEE 1800 equivalents: a constant function `cvw::_fm_clog2(...)` in `cvw.sv` and a `localparam int _FM_XLEN = P.XLEN;` alias in `amoread.sv`.

### 3. XiangShan 64-bit Pipelined `ArrayMultiplier`
```bash
./build/neo -f benchmarks/array_multiplier/run_array_mult_ng45.tcl  # 500 MHz (2.00 ns) on Nangate45
```

### 4. Suite40 (40 SystemVerilog Datapath, Crypto, DSP, Memory & Control Designs)
Contains `suite_a` (20 designs: ALU, MAC, dot4, FIR, CORDIC, CRC32, AES, SHA-256, crossbar, FIFO, CAM, CLZ/CTZ, FP16 MAC, Radix-4 divider, bitonic sort, 4-way cache tag, AXI FSM, BF16 dot4, ECC, address wrap) and `suite_b` (20 designs: FFT butterfly, integer sqrt, ChaCha20, Keccak-f[400], GF(256), CLMUL, Viterbi ACS, IIR biquad, LZ77, Huffman, WRR arbiter, IPv4 LPM TCAM, 2R1W regfile, OoO scoreboard, RGB-to-YUV, Sobel 3x3, UART/SPI+CRC, FP32 add/sub, BLAKE2s, NoC router):
```bash
python3 benchmarks/suite40/run_suite40_ng45.py                  # Run all 40 designs on Nangate45
python3 benchmarks/suite40/run_suite40_ng45.py --filter mac32   # Run a single matching design
```
