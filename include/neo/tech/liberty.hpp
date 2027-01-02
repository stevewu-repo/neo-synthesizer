// Copyright 2026 Steve Wu
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace neo::tech {

/// Boolean expression AST parsed from a Liberty `function : "..."` attribute.
struct BoolExpr {
    enum class Kind : uint8_t { Const0, Const1, Var, Not, And, Or, Xor };
    Kind kind = Kind::Const0;
    std::string var;
    std::unique_ptr<BoolExpr> left;
    std::unique_ptr<BoolExpr> right;

    BoolExpr() = default;
    explicit BoolExpr(Kind k) : kind(k) {}
    BoolExpr(const BoolExpr& other);
    BoolExpr& operator=(const BoolExpr& other);
    BoolExpr(BoolExpr&&) noexcept = default;
    BoolExpr& operator=(BoolExpr&&) noexcept = default;

    /// Evaluate expression under a pin -> bool map.
    bool eval(const std::map<std::string, bool>& env) const;

    /// Compute 16-bit truth table for up to 4 ordered input pin names.
    uint16_t truth_table(const std::vector<std::string>& ordered_inputs) const;

    /// Compute 32-bit truth table for up to 5 ordered input pin names.
    uint32_t truth_table_5(const std::vector<std::string>& ordered_inputs) const;
};

/// 1D or 2D Non-Linear Delay Model (NLDM) lookup table with bilinear interpolation.
/// Convention: axis1 = input slew (ns), axis2 = output load capacitance (pF).
/// When `swap_axes == true`, axis1 is capacitance and axis2 is slew.
struct NldmTable {
    std::vector<double> index_1;
    std::vector<double> index_2;
    std::vector<double> values; // row-major: index_1.size() * max(1, index_2.size())
    bool swap_axes = false;

    bool empty() const { return values.empty(); }

    /// Bilinear interpolation (with clamping/linear extrapolation at boundaries).
    double lookup(double input_slew_ns, double load_cap_pf) const;
};

enum class TimingSense : uint8_t { PositiveUnate, NegativeUnate, NonUnate };

struct TimingArc {
    std::string related_pin;
    std::string timing_type; // e.g. "combinational", "rising_edge", "setup_rising", "clear"
    TimingSense timing_sense = TimingSense::NonUnate;
    bool has_timing_sense    = false;
    double intrinsic_rise  = 0.0; // ns (used when no NLDM table)
    double intrinsic_fall  = 0.0; // ns
    double rise_resistance = 0.0; // ns / pF
    double fall_resistance = 0.0; // ns / pF
    NldmTable cell_rise;
    NldmTable cell_fall;
    NldmTable rise_transition;
    NldmTable fall_transition;

    bool has_rise() const {
        return !cell_rise.empty() || intrinsic_rise != 0.0 || rise_resistance != 0.0;
    }
    bool has_fall() const {
        return !cell_fall.empty() || intrinsic_fall != 0.0 || fall_resistance != 0.0;
    }

    /// Output-rise delay for given load capacitance (pF) and input slew (ns).
    double rise_delay(double load_cap_pf, double input_slew_ns = 0.03) const {
        double dr = !cell_rise.empty()
                        ? cell_rise.lookup(input_slew_ns, load_cap_pf)
                        : (intrinsic_rise + rise_resistance * load_cap_pf);
        return dr > 0.0 ? dr : 0.0;
    }

    /// Output-fall delay for given load capacitance (pF) and input slew (ns).
    double fall_delay(double load_cap_pf, double input_slew_ns = 0.03) const {
        double df = !cell_fall.empty()
                        ? cell_fall.lookup(input_slew_ns, load_cap_pf)
                        : (intrinsic_fall + fall_resistance * load_cap_pf);
        return df > 0.0 ? df : 0.0;
    }

    /// Delay for specific output transition (`out_rf`: 0 = Rise, 1 = Fall).
    double delay(int out_rf, double load_cap_pf, double input_slew_ns = 0.03) const {
        return out_rf == 0 ? rise_delay(load_cap_pf, input_slew_ns)
                           : fall_delay(load_cap_pf, input_slew_ns);
    }

    /// Output transition time (slew, ns) for specific output transition (`out_rf`: 0 = Rise, 1 = Fall).
    double transition(int out_rf, double load_cap_pf, double input_slew_ns = 0.03) const {
        const NldmTable& tbl = (out_rf == 0) ? rise_transition : fall_transition;
        if (!tbl.empty()) {
            double t = tbl.lookup(input_slew_ns, load_cap_pf);
            return t > 0.001 ? t : 0.001;
        }
        double d = delay(out_rf, load_cap_pf, input_slew_ns);
        return d > 0.015 ? (0.8 * d) : 0.015;
    }

    /// Compute worst-case (max rise/fall) delay for given load capacitance (pF) and slew (ns).
    double max_delay(double load_cap_pf, double input_slew_ns = 0.03) const {
        double dr = rise_delay(load_cap_pf, input_slew_ns);
        double df = fall_delay(load_cap_pf, input_slew_ns);
        return dr > df ? dr : df;
    }

    /// Compute worst-case (max rise/fall) output transition time (slew, ns).
    double max_transition(double load_cap_pf, double input_slew_ns = 0.03) const {
        double tr = transition(0, load_cap_pf, input_slew_ns);
        double tf = transition(1, load_cap_pf, input_slew_ns);
        return tr > tf ? tr : tf;
    }
};

enum class PinDir : uint8_t { Input, Output, InOut, Internal };

struct PowerArc {
    std::string related_pin;
    NldmTable rise_power;
    NldmTable fall_power;

    /// Average internal switching energy (in raw library power-energy units) per transition.
    double avg_energy(double load_cap_pf, double input_slew_ns = 0.03) const {
        double sum = 0.0;
        int cnt = 0;
        if (!rise_power.empty()) {
            sum += std::max(0.0, rise_power.lookup(input_slew_ns, load_cap_pf));
            ++cnt;
        }
        if (!fall_power.empty()) {
            sum += std::max(0.0, fall_power.lookup(input_slew_ns, load_cap_pf));
            ++cnt;
        }
        return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
    }
};

struct LibertyPin {
    std::string name;
    PinDir direction = PinDir::Input;
    double capacitance = 0.0; // pF
    double max_capacitance = 0.0; // pF (0 = unspecified)
    bool is_clock = false;
    bool is_cg_clock = false;
    bool is_cg_enable = false;
    bool is_cg_test = false;
    bool is_cg_out = false;
    bool has_three_state = false;
    std::string function_str;
    std::optional<BoolExpr> function;
    std::vector<TimingArc> timing_arcs;
    std::vector<PowerArc> internal_powers;
};

struct LibertyIcgInfo {
    std::string style;      // e.g. "latch_posedge_precontrol"
    std::string clk_pin;    // clock_gate_clock_pin (e.g. "CP")
    std::string enable_pin; // clock_gate_enable_pin (e.g. "E")
    std::string test_pin;   // clock_gate_test_pin (e.g. "TE")
    std::string out_pin;    // clock_gate_out_pin (e.g. "Q")
    bool posedge = true;
};

struct LibertyFfInfo {
    std::string iq_name;
    std::string iqn_name;
    std::string clocked_on;
    std::string next_state;
    std::string clear;
    std::string preset;
    bool clk_posedge = true;
    bool has_clear   = false;
    bool clear_active_high = true;
    bool has_preset  = false;
    bool preset_active_high = true;
    bool has_enable  = false;
    std::string enable_pin;
    bool enable_active_high = true;
    bool simple_next_state = true; // false for scan flops like (SE*SI)+(!SE*D)
};

struct LibertyLatchInfo {
    std::string iq_name;
    std::string iqn_name;
    std::string enable_pin;
    std::string data_pin;
    std::string clear_pin;
    std::string preset_pin;
    bool enable_active_high = true;
    bool has_clear          = false;
    bool clear_active_high  = true;
    bool has_preset         = false;
    bool preset_active_high = true;
};

struct LibertyCell {
    std::string name;
    double area = 1.0;
    double leakage_power_w = 0.0; // static leakage power in Watts
    bool dont_use = false;
    bool dont_touch = false;
    bool is_sequential = false;
    bool is_latch = false;
    bool is_clock_gate = false;
    bool is_macro = false;
    std::optional<LibertyFfInfo> ff;
    std::optional<LibertyLatchInfo> latch;
    std::optional<LibertyIcgInfo> icg;
    std::vector<LibertyPin> pins;

    std::vector<const LibertyPin*> input_pins() const;
    std::vector<const LibertyPin*> output_pins() const;
    const LibertyPin* find_pin(const std::string& pin_name) const;
    /// Primary (non-inverted for sequential) output pin.
    const LibertyPin* primary_output() const;

    /// Max output load capacitance (pF) of primary output pin (0.0 if unspecified).
    double max_output_capacitance() const {
        const LibertyPin* outp = primary_output();
        return outp ? outp->max_capacitance : 0.0;
    }

    /// Ordered non-clock input pin names (used for combinational truth tables).
    std::vector<std::string> comb_input_names() const;

    /// 16-bit truth table for single-output combinational cells with <= 4 inputs.
    std::optional<uint16_t> comb_truth_table() const;

    /// 32-bit truth table for single-output combinational cells with <= 5 inputs.
    std::optional<uint32_t> comb_truth_table_5() const;

    /// Worst-case combinational pin-to-pin delay for a given output load capacitance.
    double max_arc_delay(const std::string& from_pin,
                         const std::string& to_pin,
                         double load_cap_pf,
                         double input_slew_ns = 0.03) const;

    /// Worst-case combinational output transition time (slew, ns).
    double max_arc_slew(const std::string& from_pin,
                        const std::string& to_pin,
                        double load_cap_pf,
                        double input_slew_ns = 0.03) const;

    /// Nominal delay with typical load (used for quick cost estimation during mapping).
    double typical_delay(double load_cap_pf = 0.005) const;

    /// Sequential timing helpers (clk->Q delay/slew and setup time; rf: 0 = Rise, 1 = Fall).
    double clk_to_q_delay(double load_cap_pf, double clk_slew_ns = 0.02) const;
    double clk_to_q_slew(double load_cap_pf, double clk_slew_ns = 0.02) const;
    double clk_to_q_delay_rf(int out_rf, double load_cap_pf, double clk_slew_ns = 0.02) const;
    double clk_to_q_slew_rf(int out_rf, double load_cap_pf, double clk_slew_ns = 0.02) const;
    /// Transparent latch D -> Q delay and output slew (rf: 0 = Rise, 1 = Fall).
    double d_to_q_delay_rf(int out_rf, double load_cap_pf, double data_slew_ns = 0.03) const;
    double d_to_q_slew_rf(int out_rf, double load_cap_pf, double data_slew_ns = 0.03) const;
    double setup_time(double data_slew_ns = 0.03, double clk_slew_ns = 0.02) const;
    double setup_time_rf(const std::string& pin_name,
                         int data_rf,
                         double data_slew_ns = 0.03,
                         double clk_slew_ns = 0.02) const;
    /// Hold constraint time (ns, may be negative in modern CMOS libraries).
    double hold_time_rf(const std::string& pin_name,
                        int data_rf,
                        double data_slew_ns = 0.03,
                        double clk_slew_ns = 0.02) const;
    /// Average internal switching energy (Joules per transition) on `out_pin` (or primary output).
    double internal_energy_j(const std::string& out_pin,
                             double load_cap_pf,
                             double input_slew_ns,
                             double energy_scale_to_j) const;
};

struct FaCellInfo {
    const LibertyCell* cell = nullptr;
    std::array<std::string, 3> in_pins; // A, B, CI
    std::string sum_pin;
    std::string cout_pin;
    bool sum_inverted  = false;
    bool cout_inverted = false;
};

struct HaCellInfo {
    const LibertyCell* cell = nullptr;
    std::array<std::string, 2> in_pins; // A, B
    std::string sum_pin;
    std::string cout_pin;
    bool sum_inverted  = false;
    bool cout_inverted = false;
};

enum class WireTreeType : uint8_t { Balanced, WorstCase, BestCase };

struct WireLoadModel {
    std::string name;
    double resistance  = 0.0; // library pulling_resistance_unit per unit length
    double capacitance = 0.0; // library capacitive_load_unit per unit length
    double area        = 0.0;
    double slope       = 0.0; // length increment per fanout beyond max table entry
    /// Sorted (fanout, length) table from Liberty `fanout_length(k, L)`.
    std::vector<std::pair<uint32_t, double>> fanout_length;

    /// Estimate wire length for a given net fanout count `fanout`.
    double estimate_length(uint32_t fanout) const;
};

struct WireLoadSelection {
    std::string name;
    struct Entry {
        double min_area = 0.0;
        double max_area = 0.0;
        std::string wire_load_name;
    };
    std::vector<Entry> entries;
};

class LibertyLibrary {
public:
    std::string name;
    double time_scale_to_ns    = 1.0;
    double cap_scale_to_pf     = 1.0;
    double res_scale_to_kohm   = 1.0;
    double nom_voltage_v       = 1.0;  // nominal supply voltage Vdd (Volts)
    double leakage_scale_to_w  = 1e-9; // leakage_power_unit -> Watts (default 1nW)
    /// Liberty internal_power table energy unit in Joules (cap_unit * 1V^2: 1fJ for fF libs, 1pJ for pF libs).
    double power_energy_scale_to_j() const { return cap_scale_to_pf * 1e-12; }
    WireTreeType default_tree_type = WireTreeType::Balanced;
    std::string default_wire_load;
    std::string default_wire_load_mode;
    std::string default_wire_load_selection;
    std::vector<WireLoadModel> wire_loads;
    std::vector<WireLoadSelection> wire_load_selections;
    std::vector<LibertyCell> cells;

    const LibertyCell* find_cell(const std::string& cell_name) const;
    const WireLoadModel* find_wire_load(const std::string& wlm_name) const;
    const WireLoadModel* select_wire_load(double design_area,
                                          const std::string& selection_name = "") const;

    /// Find the smallest-area usable 2-output Full Adder (S=A^B^CI, CO=MAJ(A,B,CI)) cell.
    std::optional<FaCellInfo> find_full_adder() const;

    /// Find the smallest-area usable 2-output Half Adder (S=A^B, CO=A&B) cell.
    std::optional<HaCellInfo> find_half_adder() const;

    /// Find a usable Integrated Clock-Gating (ICG) cell (e.g. CKLNQD*) sized for `fanout_hint` flops.
    /// When `allow_dont_use_fallback` is true (explicit `compile_ultra -gate_clock`) and zero
    /// non-`dont_use` ICG cells exist (e.g. broad `set_dont_use */*CK*` excluded clock-tree
    /// buffers along with `CKLNQD*`), falls back to library `clock_gating_integrated_cell` cells,
    /// matching Synopsys DC's `-gate_clock` behavior while keeping clock buffers excluded from logic.
    const LibertyCell* find_clock_gate(bool posedge = true,
                                       uint32_t fanout_hint = 16,
                                       bool allow_dont_use_fallback = false) const;

    /// Mark all cells matching a glob pattern (e.g. "CK*", "*SK*", "*D0*") as `dont_use`.
    /// Returns the number of newly marked cells.
    uint32_t apply_dont_use(const std::string& glob_pattern);

    /// Merge cells from another Liberty library (e.g., multi-Vt RVT/LVT/HVT) without duplicates.
    /// Returns the number of newly added cells.
    uint32_t merge_from(LibertyLibrary&& other);

    /// Find all usable cells functionally equivalent to `cell` (same pin names & truth table
    /// or sequential signature), sorted by ascending area (drive-strength family).
    std::vector<const LibertyCell*> equivalent_cells(const LibertyCell& cell) const;

    /// Parse a Liberty Boolean expression string (e.g. "!(A1 A2)" or "!(A1 * A2 + B)").
    static std::optional<BoolExpr> parse_function(const std::string& expr_str,
                                                  std::string* err = nullptr);

    /// Parse a Liberty (.lib) file from disk (streaming parser; handles 100MB+ foundry .libs).
    static std::optional<LibertyLibrary> parse_file(const std::string& path,
                                                    std::string* err = nullptr);

    /// Parse a Liberty (.lib) file from an in-memory string.
    static std::optional<LibertyLibrary> parse_string(const std::string& text,
                                                      std::string* err = nullptr);
};

} // namespace neo::tech
