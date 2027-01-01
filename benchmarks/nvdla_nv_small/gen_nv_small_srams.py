#!/usr/bin/env python3
"""
Generate 1R1W FreePDK45 (45nm) black-box SRAM macros (.lib, .lef, .v, .bb.v) for
NVIDIA NVDLA nv_small using bsg_fakeram's CACTI model, plus exact NVDLA wrappers.
"""
import math
import os
import subprocess
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent
BSG_DIR = BASE / "bsg_fakeram"
CACTI_DIR = BSG_DIR / "tools" / "cacti"
OUT_SRAMS = BASE / "srams"
OUT_WRAPS = BASE / "sram_wrappers"

sys.path.insert(0, str(BSG_DIR / "scripts"))
from utils.cacti_config import cacti_config

# Exact 20 reachable RAM modules instantiated by NV_nvdla (nv_small):
# (nvdla_module_name, kind, depth, width)
NV_SMALL_RAMS = [
    ("nv_ram_rws_256x64",    "rws",    256, 64),
    ("nv_ram_rws_16x64",     "rws",     16, 64),
    ("nv_ram_rwsp_61x65",    "rwsp",    61, 65),
    ("nv_ram_rws_128x18",    "rws",    128, 18),
    ("nv_ram_rwsthp_80x15",  "rwsthp",  80, 15),
    ("nv_ram_rwsthp_80x9",   "rwsthp",  80,  9),
    ("nv_ram_rwsthp_60x21",  "rwsthp",  60, 21),
    ("nv_ram_rwsp_80x65",    "rwsp",    80, 65),
    ("nv_ram_rwsp_160x65",   "rwsp",   160, 65),
    ("nv_ram_rwsp_160x16",   "rwsp",   160, 16),
    ("nv_ram_rwsp_128x6",    "rwsp",   128,  6),
    ("nv_ram_rwsp_8x65",     "rwsp",     8, 65),
    ("nv_ram_rwsthp_19x4",   "rwsthp",  19,  4),
    ("nv_ram_rwst_256x8",    "rwst",   256,  8),
    ("nv_ram_rwsp_80x14",    "rwsp",    80, 14),
    ("nv_ram_rws_16x256",    "rws",     16, 256),
    ("nv_ram_rws_16x272",    "rws",     16, 272),
    ("nv_ram_rwsp_128x11",   "rwsp",   128, 11),
    ("nv_ram_rws_256x3",     "rws",    256,  3),
    ("nv_ram_rws_256x7",     "rws",    256,  7),
]

TECH_NM = 45
TECH_UM = 0.045
VOLTAGE = 1.1
SNAP_W_NM = 190
SNAP_H_NM = 1400
PIN_W_UM = 0.070
PIN_PITCH_UM = 0.140


def next_pow2(n: int) -> int:
    p = 1
    while p < n:
        p <<= 1
    return p


def run_cacti_1r1w(work_dir: Path, depth: int, width: int):
    """Run bsg_fakeram's CACTI for a 1R1W SRAM (clamping tiny sizes for CACTI stability)."""
    w_bytes = max(1, math.ceil(width / 8.0))
    # CACTI requires power-of-2 block size & capacity >= 64 bytes and >= 8*block_size
    cacti_blk = max(1, next_pow2(w_bytes))
    cacti_depth = max(16, next_pow2(depth))
    cacti_size = max(64, cacti_blk * cacti_depth)
    if cacti_size < cacti_blk * 8:
        cacti_size = cacti_blk * 8

    cfg_path = work_dir / "cacti.cfg"
    # rw_ports=0, exclusive_read=1, exclusive_write=1
    cfg_txt = cacti_config.format(
        cacti_size, cacti_blk, 0, 1, 1, TECH_UM, cacti_blk * 8, 1, "ram"
    )
    cfg_path.write_text(cfg_txt)

    out_path = work_dir / "cacti.cfg.out"
    if out_path.exists():
        out_path.unlink()

    subprocess.run(
        [str(CACTI_DIR / "cacti"), "-infile", str(cfg_path)],
        cwd=str(CACTI_DIR),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )

    if out_path.exists():
        lines = [ln.strip() for ln in out_path.read_text().splitlines() if ln.strip()]
        if len(lines) >= 2:
            cols = [c.strip() for c in lines[-1].split(",")]
            try:
                access_ns = float(cols[4])
                cycle_ns = float(cols[5])
                rd_nj = float(cols[7])
                wr_nj = float(cols[8])
                leak_mw = float(cols[9])
                fo4_ps = float(cols[11])
                w_um = float(cols[12])
                h_um = float(cols[13])
                # Scale area linearly if CACTI clamped tiny sizes upward
                scale = min(1.0, (depth * width) / float(cacti_size * 8))
                if scale < 0.99:
                    s_lin = math.sqrt(max(0.25, scale))
                    w_um *= s_lin
                    h_um *= s_lin
                return access_ns, cycle_ns, rd_nj, wr_nj, leak_mw, fo4_ps, w_um, h_um
            except (ValueError, IndexError):
                pass

    # Fallback analytical 45nm estimate if CACTI declined an extreme aspect ratio
    bits_total = depth * width
    area_um2 = max(150.0, bits_total * 0.55)
    w_um = math.sqrt(area_um2)
    h_um = area_um2 / w_um
    access_ns = 0.35 + 0.04 * math.log2(max(16, depth))
    return access_ns, access_ns * 1.15, 0.005, 0.005, 0.01, 18.0, w_um, h_um


def gen_lib_1r1w(out_dir: Path, name: str, depth: int, width: int, m: dict):
    addr_w = max(1, math.ceil(math.log2(depth)))
    cap = 0.005
    fo4 = max(0.015, m["fo4_ps"] / 1000.0)
    min_slew, max_slew = fo4, 25.0 * fo4
    min_load, max_load = cap, 100.0 * cap
    slew_idx = f"{min_slew:.3f}, {max_slew:.3f}"
    load_idx = f"{min_load:.3f}, {max_load:.3f}"
    tcq = m["access_ns"]
    tsetup = 0.050
    thold = 0.050

    def timing_setup_hold():
        return f"""        timing() {{
            related_pin     : "clk";
            timing_type     : setup_rising;
            rise_constraint({name}_constraint_template) {{
                index_1 ("{slew_idx}");
                index_2 ("{slew_idx}");
                values ("{tsetup:.3f}, {tsetup:.3f}", "{tsetup:.3f}, {tsetup:.3f}");
            }}
            fall_constraint({name}_constraint_template) {{
                index_1 ("{slew_idx}");
                index_2 ("{slew_idx}");
                values ("{tsetup:.3f}, {tsetup:.3f}", "{tsetup:.3f}, {tsetup:.3f}");
            }}
        }}
        timing() {{
            related_pin     : "clk";
            timing_type     : hold_rising;
            rise_constraint({name}_constraint_template) {{
                index_1 ("{slew_idx}");
                index_2 ("{slew_idx}");
                values ("{thold:.3f}, {thold:.3f}", "{thold:.3f}, {thold:.3f}");
            }}
            fall_constraint({name}_constraint_template) {{
                index_1 ("{slew_idx}");
                index_2 ("{slew_idx}");
                values ("{thold:.3f}, {thold:.3f}", "{thold:.3f}, {thold:.3f}");
            }}
        }}"""

    txt = f"""library({name}) {{
    technology (cmos);
    delay_model : table_lookup;
    time_unit : "1ns";
    voltage_unit : "1V";
    current_unit : "1uA";
    leakage_power_unit : "1uW";
    nom_process : 1;
    nom_temperature : 25.000;
    nom_voltage : {VOLTAGE};
    capacitive_load_unit (1,pf);
    pulling_resistance_unit : "1kohm";
    operating_conditions(tt_1.1_25.0) {{
        process : 1;
        temperature : 25.000;
        voltage : {VOLTAGE};
        tree_type : balanced_tree;
    }}
    default_operating_conditions : tt_1.1_25.0;
    slew_lower_threshold_pct_fall : 20.000;
    slew_upper_threshold_pct_fall : 80.000;
    slew_lower_threshold_pct_rise : 20.000;
    slew_upper_threshold_pct_rise : 80.000;
    input_threshold_pct_fall : 50.000;
    input_threshold_pct_rise : 50.000;
    output_threshold_pct_fall : 50.000;
    output_threshold_pct_rise : 50.000;

    lu_table_template({name}_mem_out_delay_template) {{
        variable_1 : input_net_transition;
        variable_2 : total_output_net_capacitance;
        index_1 ("{slew_idx}");
        index_2 ("{load_idx}");
    }}
    lu_table_template({name}_mem_out_slew_template) {{
        variable_1 : total_output_net_capacitance;
        index_1 ("{load_idx}");
    }}
    lu_table_template({name}_constraint_template) {{
        variable_1 : related_pin_transition;
        variable_2 : constrained_pin_transition;
        index_1 ("{slew_idx}");
        index_2 ("{slew_idx}");
    }}
    type ({name}_DATA) {{
        base_type : array;
        data_type : bit;
        bit_width : {width};
        bit_from : {width - 1};
        bit_to : 0;
        downto : true;
    }}
    type ({name}_ADDRESS) {{
        base_type : array;
        data_type : bit;
        bit_width : {addr_w};
        bit_from : {addr_w - 1};
        bit_to : 0;
        downto : true;
    }}

    cell({name}) {{
        area : {m['area_um2']:.3f};
        interface_timing : true;
        is_macro_cell : true;
        memory() {{
            type : ram;
            address_width : {addr_w};
            word_width : {width};
        }}
        pin(clk) {{
            direction : input;
            capacitance : {cap * 5:.3f};
            clock : true;
            min_period : {m['cycle_ns']:.3f};
        }}
        pin(re) {{
            direction : input;
            capacitance : {cap:.3f};
{timing_setup_hold()}
        }}
        pin(we) {{
            direction : input;
            capacitance : {cap:.3f};
{timing_setup_hold()}
        }}
        bus(ra) {{
            bus_type : {name}_ADDRESS;
            direction : input;
            capacitance : {cap:.3f};
{timing_setup_hold()}
        }}
        bus(wa) {{
            bus_type : {name}_ADDRESS;
            direction : input;
            capacitance : {cap:.3f};
{timing_setup_hold()}
        }}
        bus(di) {{
            bus_type : {name}_DATA;
            direction : input;
            capacitance : {cap:.3f};
{timing_setup_hold()}
        }}
        bus(dout) {{
            bus_type : {name}_DATA;
            direction : output;
            max_capacitance : {max_load:.3f};
            timing() {{
                related_pin : "clk";
                timing_type : rising_edge;
                timing_sense : non_unate;
                cell_rise({name}_mem_out_delay_template) {{
                    index_1 ("{slew_idx}");
                    index_2 ("{load_idx}");
                    values ("{tcq:.3f}, {tcq + 0.08:.3f}", "{tcq + 0.04:.3f}, {tcq + 0.12:.3f}");
                }}
                cell_fall({name}_mem_out_delay_template) {{
                    index_1 ("{slew_idx}");
                    index_2 ("{load_idx}");
                    values ("{tcq:.3f}, {tcq + 0.08:.3f}", "{tcq + 0.04:.3f}, {tcq + 0.12:.3f}");
                }}
                rise_transition({name}_mem_out_slew_template) {{
                    index_1 ("{load_idx}");
                    values ("{min_slew * 2:.3f}, {min_slew * 8:.3f}");
                }}
                fall_transition({name}_mem_out_slew_template) {{
                    index_1 ("{load_idx}");
                    values ("{min_slew * 2:.3f}, {min_slew * 8:.3f}");
                }}
            }}
        }}
        cell_leakage_power : {m['leak_mw'] * 1000.0:.3f};
    }}
}}
"""
    (out_dir / f"{name}.lib").write_text(txt)


def gen_verilog_1r1w(out_dir: Path, name: str, depth: int, width: int):
    addr_w = max(1, math.ceil(math.log2(depth)))
    beh = f"""module {name} (
    input                   clk,
    input  [{addr_w-1}:0]   ra,
    input                   re,
    output reg [{width-1}:0] dout,
    input  [{addr_w-1}:0]   wa,
    input                   we,
    input  [{width-1}:0]    di
);
    reg [{width-1}:0] mem [0:{depth-1}];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
"""
    bb = f"""(* blackbox *)
module {name} (
    input                   clk,
    input  [{addr_w-1}:0]   ra,
    input                   re,
    output [{width-1}:0]    dout,
    input  [{addr_w-1}:0]   wa,
    input                   we,
    input  [{width-1}:0]    di
);
endmodule
"""
    (out_dir / f"{name}.v").write_text(beh)
    (out_dir / f"{name}.bb.v").write_text(bb)


def gen_lef_1r1w(out_dir: Path, name: str, depth: int, width: int, m: dict):
    addr_w = max(1, math.ceil(math.log2(depth)))
    num_pins = 2 * width + 2 * addr_w + 3
    min_h = max(m["h_um"], (num_pins + 24) * PIN_PITCH_UM)
    h_um = math.ceil((min_h * 1000.0) / SNAP_H_NM) * SNAP_H_NM / 1000.0
    w_um = max(m["w_um"], 10.0)
    w_um = math.ceil((w_um * 1000.0) / SNAP_W_NM) * SNAP_W_NM / 1000.0

    pins = (
        [(f"dout[{i}]", "OUTPUT") for i in range(width)]
        + [(f"di[{i}]", "INPUT") for i in range(width)]
        + [(f"ra[{i}]", "INPUT") for i in range(addr_w)]
        + [(f"wa[{i}]", "INPUT") for i in range(addr_w)]
        + [("re", "INPUT"), ("we", "INPUT"), ("clk", "INPUT")]
    )
    y_step = 10 * PIN_PITCH_UM
    lines = [
        "VERSION 5.7 ;",
        'BUSBITCHARS "[]" ;',
        f"MACRO {name}",
        f"  FOREIGN {name} 0 0 ;",
        "  SYMMETRY X Y R90 ;",
        f"  SIZE {w_um:.3f} BY {h_um:.3f} ;",
        "  CLASS BLOCK ;",
    ]
    for pname, pdir in pins:
        lines += [
            f"  PIN {pname}",
            f"    DIRECTION {pdir} ;",
            "    USE SIGNAL ;",
            "    PORT",
            "      LAYER metal3 ;",
            f"        RECT 0.000 {y_step:.3f} {PIN_W_UM:.3f} {y_step + PIN_W_UM:.3f} ;",
            "    END",
            f"  END {pname}",
        ]
        y_step += PIN_PITCH_UM
    lines += [
        "  OBS",
        "    LAYER metal1 ;",
        f"      RECT 0.000 0.000 {w_um:.3f} {h_um:.3f} ;",
        "    LAYER metal2 ;",
        f"      RECT 0.000 0.000 {w_um:.3f} {h_um:.3f} ;",
        "    LAYER metal3 ;",
        f"      RECT {PIN_W_UM:.3f} 0.000 {w_um:.3f} {h_um:.3f} ;",
        "  END",
        f"END {name}",
        "END LIBRARY",
    ]
    (out_dir / f"{name}.lef").write_text("\n".join(lines) + "\n")


def gen_nvdla_wrapper(nv_name: str, kind: str, depth: int, width: int, macro_name: str):
    addr_w = max(1, math.ceil(math.log2(depth)))
    if kind in ("rws", "rwst"):
        txt = f"""module {nv_name} (
    input               clk,
    input  [{addr_w-1}:0] ra,
    input               re,
    output [{width-1}:0]  dout,
    input  [{addr_w-1}:0] wa,
    input               we,
    input  [{width-1}:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    {macro_name} u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout),
        .wa(wa), .we(we), .di(di)
    );
endmodule
"""
    elif kind == "rwsp":
        txt = f"""module {nv_name} (
    input               clk,
    input  [{addr_w-1}:0] ra,
    input               re,
    input               ore,
    output reg [{width-1}:0] dout,
    input  [{addr_w-1}:0] wa,
    input               we,
    input  [{width-1}:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    wire [{width-1}:0] dout_ram;
    {macro_name} u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout_ram),
        .wa(wa), .we(we), .di(di)
    );
    always @(posedge clk) begin
        if (ore) dout <= dout_ram;
    end
endmodule
"""
    elif kind == "rwsthp":
        txt = f"""module {nv_name} (
    input               clk,
    input  [{addr_w-1}:0] ra,
    input               re,
    input               ore,
    output reg [{width-1}:0] dout,
    input  [{addr_w-1}:0] wa,
    input               we,
    input  [{width-1}:0]  di,
    input               byp_sel,
    input  [{width-1}:0]  dbyp,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    wire [{width-1}:0] dout_ram;
    {macro_name} u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout_ram),
        .wa(wa), .we(we), .di(di)
    );
    always @(posedge clk) begin
        if (ore) dout <= byp_sel ? dbyp : dout_ram;
    end
endmodule
"""
    else:
        raise ValueError(kind)
    (OUT_WRAPS / f"{nv_name}.v").write_text(txt)


def main():
    OUT_SRAMS.mkdir(parents=True, exist_ok=True)
    OUT_WRAPS.mkdir(parents=True, exist_ok=True)
    seen_geom = {}
    for nv_name, kind, depth, width in NV_SMALL_RAMS:
        macro_name = f"fakeram45_{depth}x{width}_1r1w"
        if macro_name not in seen_geom:
            sdir = OUT_SRAMS / macro_name
            sdir.mkdir(parents=True, exist_ok=True)
            access_ns, cycle_ns, rd_nj, wr_nj, leak_mw, fo4_ps, w_um, h_um = run_cacti_1r1w(
                sdir, depth, width
            )
            w_um = math.ceil((w_um * 1000.0) / SNAP_W_NM) * SNAP_W_NM / 1000.0
            h_um = math.ceil((h_um * 1000.0) / SNAP_H_NM) * SNAP_H_NM / 1000.0
            m = dict(
                access_ns=access_ns,
                cycle_ns=cycle_ns,
                leak_mw=leak_mw,
                fo4_ps=fo4_ps,
                w_um=w_um,
                h_um=h_um,
                area_um2=w_um * h_um,
            )
            gen_lib_1r1w(sdir, macro_name, depth, width, m)
            gen_verilog_1r1w(sdir, macro_name, depth, width)
            gen_lef_1r1w(sdir, macro_name, depth, width, m)
            seen_geom[macro_name] = m
            print(f"[FAKERAM45] {macro_name:28s}: {w_um:6.1f}x{h_um:6.1f} um ({m['area_um2']:8.1f} um^2), tcq={access_ns:.3f} ns")
        gen_nvdla_wrapper(nv_name, kind, depth, width, macro_name)
    print(f"\nGenerated {len(seen_geom)} unique 1R1W SRAM macros + {len(NV_SMALL_RAMS)} NVDLA wrappers.")


if __name__ == "__main__":
    main()
