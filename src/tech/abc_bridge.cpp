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

#include "neo/tech/abc_bridge.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace neo::tech {

namespace {

using namespace neo::ir;
using namespace neo::aig;

std::atomic<uint64_t> g_abc_run_seq{0};

bool is_executable_file(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return false;
#ifndef _WIN32
    return ::access(p.c_str(), X_OK) == 0;
#else
    return true;
#endif
}

std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

/// Convert Neo BoolExpr AST into SIS/ABC `.genlib` Boolean formula (`!`, `*`, `+`, `CONST0`, `CONST1`).
std::string expr_to_genlib(const BoolExpr& e) {
    switch (e.kind) {
        case BoolExpr::Kind::Const0:
            return "CONST0";
        case BoolExpr::Kind::Const1:
            return "CONST1";
        case BoolExpr::Kind::Var:
            return e.var;
        case BoolExpr::Kind::Not:
            return "!(" + expr_to_genlib(*e.left) + ")";
        case BoolExpr::Kind::And:
            return "(" + expr_to_genlib(*e.left) + "*" + expr_to_genlib(*e.right) + ")";
        case BoolExpr::Kind::Or:
            return "(" + expr_to_genlib(*e.left) + "+" + expr_to_genlib(*e.right) + ")";
        case BoolExpr::Kind::Xor: {
            const std::string a = expr_to_genlib(*e.left);
            const std::string b = expr_to_genlib(*e.right);
            return "((" + a + "*!(" + b + "))+(!(" + a + ")*" + b + "))";
        }
    }
    return "CONST0";
}

void collect_expr_vars(const BoolExpr& e, std::unordered_set<std::string>& out) {
    switch (e.kind) {
        case BoolExpr::Kind::Var:
            out.insert(e.var);
            break;
        case BoolExpr::Kind::Not:
            if (e.left) collect_expr_vars(*e.left, out);
            break;
        case BoolExpr::Kind::And:
        case BoolExpr::Kind::Or:
        case BoolExpr::Kind::Xor:
            if (e.left) collect_expr_vars(*e.left, out);
            if (e.right) collect_expr_vars(*e.right, out);
            break;
        case BoolExpr::Kind::Const0:
        case BoolExpr::Kind::Const1:
            break;
    }
}

/// Determine pin unateness for `.genlib` (`NONINV`, `INV`, or `UNKNOWN`).
std::string pin_phase_str(const LibertyCell& cell, const std::string& pin_name, const std::string& out_pin) {
    bool pos = false;
    bool neg = false;
    if (const LibertyPin* op = cell.find_pin(out_pin)) {
        for (const auto& t : op->timing_arcs) {
            if (t.related_pin != pin_name || !t.has_timing_sense) continue;
            if (t.timing_sense == TimingSense::PositiveUnate) pos = true;
            else if (t.timing_sense == TimingSense::NegativeUnate) neg = true;
            else if (t.timing_sense == TimingSense::NonUnate) { pos = true; neg = true; }
        }
    }
    if (pos && !neg) return "NONINV";
    if (neg && !pos) return "INV";
    return "UNKNOWN";
}

void encode_aiger_uleb(std::ostream& os, uint32_t x) {
    while (x >= 0x80u) {
        os.put(static_cast<char>((x & 0x7Fu) | 0x80u));
        x >>= 7;
    }
    os.put(static_cast<char>(x));
}

bool write_binary_aiger(const std::filesystem::path& path, const Aig& aig) {
    std::ofstream os(path, std::ios::binary);
    if (!os) return false;

    const uint32_t n = aig.num_nodes();
    std::vector<uint32_t> pi_nodes;
    std::vector<uint32_t> and_nodes;
    pi_nodes.reserve(aig.pis().size());
    and_nodes.reserve(aig.num_ands());

    // Map Neo node ID -> AIGER variable index (0=const0, 1..I=PIs, I+1..I+A=ANDs in topo order).
    std::vector<uint32_t> node_to_avar(n, 0);
    for (uint32_t pi : aig.pis()) {
        pi_nodes.push_back(pi);
        node_to_avar[pi] = static_cast<uint32_t>(pi_nodes.size());
    }
    const uint32_t num_i = static_cast<uint32_t>(pi_nodes.size());
    for (uint32_t v = 1; v < n; ++v) {
        if (aig.node(v).is_and()) {
            and_nodes.push_back(v);
            node_to_avar[v] = num_i + static_cast<uint32_t>(and_nodes.size());
        }
    }
    const uint32_t num_a = static_cast<uint32_t>(and_nodes.size());
    const uint32_t num_m = num_i + num_a;
    const uint32_t num_o = static_cast<uint32_t>(aig.pos().size());

    auto to_alit = [&](AigLit l) -> uint32_t {
        const uint32_t v = aig_var(l);
        const uint32_t av = (v < n) ? node_to_avar[v] : 0u;
        return (av << 1) | (aig_is_neg(l) ? 1u : 0u);
    };

    os << "aig " << num_m << " " << num_i << " 0 " << num_o << " " << num_a << "\n";
    for (AigLit po : aig.pos()) {
        os << to_alit(po) << "\n";
    }
    for (uint32_t v : and_nodes) {
        const AigNode& nd = aig.node(v);
        const uint32_t lhs = node_to_avar[v] << 1;
        uint32_t r0 = to_alit(nd.left);
        uint32_t r1 = to_alit(nd.right);
        if (r0 < r1) std::swap(r0, r1);
        encode_aiger_uleb(os, lhs - r0);
        encode_aiger_uleb(os, r0 - r1);
    }
    // Symbol table matching `.constr` and `.blif` PI/PO names (`pi0..pi{I-1}`, `po0..po{O-1}`).
    for (uint32_t i = 0; i < num_i; ++i) {
        os << "i" << i << " pi" << i << "\n";
    }
    for (uint32_t j = 0; j < num_o; ++j) {
        os << "o" << j << " po" << j << "\n";
    }
    return os.good();
}

bool write_genlib(const std::filesystem::path& path,
                  const LibertyLibrary& lib,
                  uint32_t* num_gates_out = nullptr,
                  bool fast_cells_only = false) {
    std::ofstream os(path);
    if (!os) return false;
    uint32_t emitted_gates = 0;

    os << std::fixed << std::setprecision(4);
    os << "GATE __neo_const0__ 0.0000 Y=CONST0;\n";
    os << "GATE __neo_const1__ 0.0000 Y=CONST1;\n";

    // Group usable combinational cells by canonical (num_inputs, formula) so huge foundry
    // libraries keep compact-to-medium drive strengths (<= 2.5x min area per family) for
    // fast, clean ABC &nf supergate generation while Neo NLDM timing_opt handles D6..D20!
    struct CandCell {
        const LibertyCell* cell = nullptr;
        std::vector<std::string> ins;
        std::string out_pin;
        std::string formula;
        bool is_buf = false;
        bool is_inv = false;
    };

    std::vector<CandCell> all_cands;
    all_cands.reserve(lib.cells.size());
    std::unordered_map<std::string, double> min_area_by_sig;
    const LibertyCell* best_buf = nullptr;
    const LibertyCell* best_inv = nullptr;

    for (const auto& cell : lib.cells) {
        if (cell.dont_use || cell.is_sequential || cell.is_clock_gate || cell.is_macro) continue;
        auto outs = cell.output_pins();
        if (outs.size() != 1 || !outs[0]->function.has_value()) continue;
        auto ins = cell.comb_input_names();
        // Cap normal global `.genlib` at <= 6 inputs (preserving fast 6-input AOI222/OAI222
        // cells on compact libraries like Nangate 45nm), and <= 3 inputs in `fast_cells_only`
        // mode for closed-loop critical-window remapping.
        constexpr size_t kMaxGenlibInputs     = 6u;
        constexpr size_t kFastGenlibMaxInputs = 3u;
        const size_t max_inputs = fast_cells_only ? kFastGenlibMaxInputs : kMaxGenlibInputs;
        if (ins.empty() || ins.size() > max_inputs) continue;

        // ABC rejects genlib gates with pins unused by the formula.
        std::unordered_set<std::string> used_vars;
        collect_expr_vars(*outs[0]->function, used_vars);
        bool all_used = true;
        for (const auto& pin : ins) {
            if (!used_vars.contains(pin)) { all_used = false; break; }
        }
        if (!all_used) continue;

        // Skip bloated 5..6-input mux cells (MUX3/MUX4 > 1.5x area of AOI222) which have weak
        // max drive strength and worse area than AOI22/OAI22/AOI222 trees (DC uses 0 MUX3/MUX4).
        if (ins.size() >= 5 && cell.name.find("MUX") != std::string::npos) continue;

        bool is_buf = false, is_inv = false;
        if (ins.size() == 1) {
            auto tt = cell.comb_truth_table();
            if (tt && *tt == 0xAAAAu) {
                is_buf = true;
                if (!best_buf || cell.area + 1e-6 < best_buf->area ||
                    (std::abs(cell.area - best_buf->area) <= 1e-6 &&
                     cell.typical_delay(0.005) < best_buf->typical_delay(0.005))) {
                    best_buf = &cell;
                }
            } else if (tt && *tt == 0x5555u) {
                is_inv = true;
                if (!best_inv || cell.area + 1e-6 < best_inv->area ||
                    (std::abs(cell.area - best_inv->area) <= 1e-6 &&
                     cell.typical_delay(0.005) < best_inv->typical_delay(0.005))) {
                    best_inv = &cell;
                }
            }
        }

        std::string f = expr_to_genlib(*outs[0]->function);
        std::string sig = std::to_string(ins.size()) + ":" + f;
        auto it = min_area_by_sig.find(sig);
        if (it == min_area_by_sig.end() || cell.area < it->second) {
            min_area_by_sig[sig] = cell.area;
        }
        all_cands.push_back(CandCell{&cell, std::move(ins), outs[0]->name, std::move(f), is_buf, is_inv});
    }

    // Calibrate ABC's 1D linear `.genlib` delay model using the Liberty library's own wire-load
    // model (fanout-2 wire capacitance + balanced-tree Elmore RC delay) and a realistic 45 ps
    // nominal input slew. Without wire-load calibration, ABC underestimates real stage delay by
    // ~2x on standard libraries (e.g. 25 ps vs 55 ps in PrimeTime) and mistakenly picks deep
    // 50-level serial ripple choices over 7-level parallel-prefix adders under `-D`.
    constexpr double kGenlibRefArea          = 1.0e5; // representative block area for WLM lookup
    constexpr uint32_t kGenlibRefFanout      = 2u;    // typical internal net fanout
    constexpr double kGenlibRefPinCapPf      = 0.004; // nominal 2-sink pin load (4 fF) for Elmore RC
    constexpr double kGenlibNominalInSlewNs  = 0.045; // realistic internal slew (45 ps vs 15 ps default)
    constexpr double kGenlibSlewSensitivity  = 0.25;  // CMOS alpha-power d(D_next)/d(S_out) slew penalty
    constexpr double kGenlibMaxWireCapPf     = 0.010; // cap sanity ceiling (10 fF)
    constexpr double kGenlibParetoLoadPf     = 0.010; // medium fanout-3..4 load (10 fF) for Pareto drive ranking
    constexpr double kGenlibMaxAreaRatio     = 4.5;   // spans D1..D6 on INV/ND2/OAI21 while excluding giant D16+
    constexpr double kGenlibMinAreaStep      = 1.01;  // deduplicate same-area D0/D0P7/D1/HVT/OPT variants
    constexpr double kGenlibMinSpeedupFrac   = 0.98;  // require >= 2% delay improvement for larger drive area
    constexpr uint32_t kMaxGenlibParetoPerSig = 6u;   // up to 6 Pareto-optimal drive points per Boolean function
    double nom_wire_cap_pf = 0.0;
    double nom_wire_rc_ps  = 0.0;
    if (const WireLoadModel* wlm = lib.select_wire_load(kGenlibRefArea)) {
        const double len = wlm->estimate_length(kGenlibRefFanout);
        if (len > 0.0) {
            nom_wire_cap_pf = std::clamp(wlm->capacitance * len * lib.cap_scale_to_pf,
                                         0.0, kGenlibMaxWireCapPf);
            const double r_wire = wlm->resistance * len * (lib.time_scale_to_ns / lib.cap_scale_to_pf);
            if (r_wire > 0.0) {
                const double inv_fo = 1.0 / static_cast<double>(kGenlibRefFanout);
                const double elmore_ns = (r_wire * inv_fo) * ((kGenlibRefPinCapPf + nom_wire_cap_pf) * inv_fo);
                nom_wire_rc_ps = elmore_ns * 1000.0;
            }
        }
    }

    // Calibrate the slew-penalty threshold from the library's own inverter (`best_inv`) at
    // nominal load so 45nm/65nm libraries (where normal inverter slews are ~80-100 ps) are not
    // artificially penalized against a 28nm 45 ps constant, while high-stack slow cells still
    // pay their true excess output-slew cost on every technology node.
    double lib_slew_ref_ns = kGenlibNominalInSlewNs;
    if (best_inv && best_inv->primary_output()) {
        const auto inv_ins = best_inv->comb_input_names();
        if (!inv_ins.empty()) {
            const double inv_slew = best_inv->max_arc_slew(
                inv_ins[0], best_inv->primary_output()->name,
                kGenlibRefPinCapPf + nom_wire_cap_pf, kGenlibNominalInSlewNs);
            if (inv_slew > lib_slew_ref_ns) lib_slew_ref_ns = inv_slew;
        }
    }

    auto raw_arc_delay_ps = [&](const LibertyCell& cell,
                                const std::string& from_pin,
                                const std::string& to_pin,
                                double load_pf) -> double {
        const double d_ns = cell.max_arc_delay(from_pin, to_pin, load_pf, kGenlibNominalInSlewNs);
        return d_ns * 1000.0 + nom_wire_rc_ps;
    };

    auto eff_arc_delay_ps = [&](const LibertyCell& cell,
                                const std::string& from_pin,
                                const std::string& to_pin,
                                double load_pf) -> double {
        const double d_ns = cell.max_arc_delay(from_pin, to_pin, load_pf, kGenlibNominalInSlewNs);
        const double s_ns = cell.max_arc_slew(from_pin, to_pin, load_pf, kGenlibNominalInSlewNs);
        const double slew_pen_ns = kGenlibSlewSensitivity * std::max(0.0, s_ns - lib_slew_ref_ns);
        return (d_ns + slew_pen_ns) * 1000.0 + nom_wire_rc_ps;
    };

    auto cell_pareto_delay_ps = [&](const CandCell& cc) -> double {
        double worst = 0.0;
        for (const auto& pname : cc.ins) {
            worst = std::max(
                worst,
                eff_arc_delay_ps(*cc.cell, pname, cc.out_pin, kGenlibParetoLoadPf + nom_wire_cap_pf));
        }
        return worst;
    };

    // Group candidates by Boolean signature and extract the strict (Area, Delay) Pareto
    // frontier per signature. On multi-Vt foundry libraries (e.g. 28nm LVT+HVT), naive
    // top-4 sorting by area fills all slots with same-area D0/D0P7/D1/HVT variants and drops
    // D2/D3/D4/D6 on fast 2..3-input gates (ND2/NR2/OAI21/AOI21), tricking ABC &nf into
    // mapping slow high-stack AOI32/OAI32/AOI33 cells on critical paths.
    std::unordered_map<std::string, std::vector<size_t>> by_sig;
    by_sig.reserve(min_area_by_sig.size());
    std::vector<std::string> sig_order;
    sig_order.reserve(min_area_by_sig.size());
    std::vector<double> cand_pdelay(all_cands.size(), 0.0);
    for (size_t i = 0; i < all_cands.size(); ++i) {
        cand_pdelay[i] = cell_pareto_delay_ps(all_cands[i]);
        std::string sig = std::to_string(all_cands[i].ins.size()) + ":" + all_cands[i].formula;
        auto [it, ins] = by_sig.emplace(sig, std::vector<size_t>{});
        if (ins) sig_order.push_back(std::move(sig));
        it->second.push_back(i);
    }

    // In `fast_cells_only` mode (closed-loop critical-window remapping), compute the library's
    // own fast 2-input reference delay `ref_2in_ps` at 10 fF and filter out slow 3-input multi-
    // stack / 2-stage cells (e.g. MAOI222, OA21, AO21, XOR3, XNR3) whose best drive exceeds
    // `1.95x` of `ref_2in_ps`. Purely Liberty-driven with zero hardcoded cell names.
    constexpr double kFastGenlibMaxDelayRatio = 1.95;
    double fast_delay_ceiling_ps = std::numeric_limits<double>::infinity();
    if (fast_cells_only) {
        double ref_2in_ps = std::numeric_limits<double>::infinity();
        for (size_t i = 0; i < all_cands.size(); ++i) {
            if (all_cands[i].ins.size() == 2) {
                ref_2in_ps = std::min(ref_2in_ps, cand_pdelay[i]);
            }
        }
        if (std::isfinite(ref_2in_ps) && ref_2in_ps > 0.0) {
            fast_delay_ceiling_ps = ref_2in_ps * kFastGenlibMaxDelayRatio;
        }
    }

    for (const std::string& sig : sig_order) {
        auto& idxs = by_sig[sig];
        if (fast_cells_only && !idxs.empty() && all_cands[idxs[0]].ins.size() >= 3) {
            double best_sig_d = std::numeric_limits<double>::infinity();
            for (size_t idx : idxs) best_sig_d = std::min(best_sig_d, cand_pdelay[idx]);
            if (best_sig_d > fast_delay_ceiling_ps) continue;
        }
        const double min_a = min_area_by_sig[sig];
        std::sort(idxs.begin(), idxs.end(), [&](size_t a, size_t b) {
            const double aa = all_cands[a].cell->area;
            const double ab = all_cands[b].cell->area;
            if (std::abs(aa - ab) > 1e-6) return aa < ab;
            return cand_pdelay[a] < cand_pdelay[b];
        });

        double last_kept_area = -1.0;
        double best_kept_d    = std::numeric_limits<double>::infinity();
        uint32_t kept_cnt     = 0;

        for (size_t idx : idxs) {
            const CandCell& cc = all_cands[idx];
            const LibertyCell& cell = *cc.cell;
            const bool mandatory = (cc.cell == best_buf || cc.cell == best_inv);
            if (!mandatory) {
                if (cell.area > min_a * kGenlibMaxAreaRatio + 0.25) continue;
                if (kept_cnt >= kMaxGenlibParetoPerSig) continue;
                if (kept_cnt > 0) {
                    if (cell.area < last_kept_area * kGenlibMinAreaStep) continue;
                    if (cand_pdelay[idx] > best_kept_d * kGenlibMinSpeedupFrac) continue;
                }
            }
            if (cell.area > last_kept_area) last_kept_area = cell.area;
            best_kept_d = std::min(best_kept_d, cand_pdelay[idx]);
            ++kept_cnt;
            ++emitted_gates;

            const double area_val = std::max(0.01, cell.area);
            os << "GATE " << cell.name << " " << area_val << " " << cc.out_pin << "=" << cc.formula << ";\n";
            for (const auto& pname : cc.ins) {
                const LibertyPin* lp = cell.find_pin(pname);
                const double cap_ff = std::max(0.1, (lp && lp->capacitance > 0.0 ? lp->capacitance : 0.001) * 1000.0);
                // Use slew-penalized delay for `fast_cells_only` critical-window remapping and
                // pure WLM-calibrated NLDM delay for global mapping so large-load slopes on
                // 45nm/65nm libraries are never artificially inflated for `&nf -D`.
                const double d_lo_ps = fast_cells_only
                    ? eff_arc_delay_ps(cell, pname, cc.out_pin, 0.001 + nom_wire_cap_pf)
                    : raw_arc_delay_ps(cell, pname, cc.out_pin, 0.001 + nom_wire_cap_pf);
                const double d_hi_ps = fast_cells_only
                    ? eff_arc_delay_ps(cell, pname, cc.out_pin, 0.020 + nom_wire_cap_pf)
                    : raw_arc_delay_ps(cell, pname, cc.out_pin, 0.020 + nom_wire_cap_pf);
                const double slope   = std::max(0.05, (d_hi_ps - d_lo_ps) / 19.0);
                const double block   = std::max(1.0, d_lo_ps - slope);
                const std::string ph = pin_phase_str(cell, pname, cc.out_pin);
                os << "  PIN " << pname << " " << ph << " " << cap_ff << " 9999.0 "
                   << block << " " << slope << " " << block << " " << slope << "\n";
            }
        }
    }

    // Guarantee a buffer gate exists for ABC `&nf` even on minimal toy libraries.
    if (!best_buf && best_inv) {
        const double ba = std::max(0.02, best_inv->area * 2.0);
        os << "GATE __neo_virt_buf__ " << ba << " Z=I;\n"
           << "  PIN I NONINV 1.0 9999.0 30.0 0.5 30.0 0.5\n";
    }
    if (num_gates_out) *num_gates_out = emitted_gates;
    return os.good();
}

bool write_constr(const std::filesystem::path& path,
                  const std::vector<double>& pi_arrivals_ns,
                  const std::vector<double>& po_required_ns,
                  double target_delay_ns,
                  double delay_margin) {
    std::ofstream os(path);
    if (!os) return false;

    // Scale `.input_arrival`, `.output_required`, and `.default_output_required` by the same
    // `delay_margin` used for `&nf -D` so `m * (arr + down) + d_comb <= m * T` gives every cone
    // (whether zero-arrival or high-arrival CSA/SRAM) uniform proportional headroom without
    // triggering global `-D` relaxation in ABC `&nf`.
    const double scale      = (target_delay_ns > 0.0) ? delay_margin : 1.0;
    const double def_req_ps = (target_delay_ns > 0.0) ? (target_delay_ns * 1000.0 * scale) : 0.0;
    os << std::fixed << std::setprecision(2);
    os << ".model top\n";
    os << ".default_input_arrival 0.00\n";
    if (def_req_ps > 0.0) {
        os << ".default_output_required " << def_req_ps << "\n";
    }
    for (size_t i = 0; i < pi_arrivals_ns.size(); ++i) {
        if (pi_arrivals_ns[i] > 1e-4) {
            os << ".input_arrival pi" << i << " " << (pi_arrivals_ns[i] * 1000.0 * scale) << "\n";
        }
    }
    if (def_req_ps > 0.0) {
        for (size_t j = 0; j < po_required_ns.size(); ++j) {
            if (po_required_ns[j] > 0.0 && std::abs(po_required_ns[j] - target_delay_ns) > 1e-4) {
                os << ".output_required po" << j << " " << (po_required_ns[j] * 1000.0 * scale) << "\n";
            }
        }
    }
    return os.good();
}

/// Split a BLIF line into whitespace-separated tokens.
std::vector<std::string> split_ws(const std::string& line) {
    std::vector<std::string> toks;
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) ++i;
        if (i >= n) break;
        size_t j = i;
        while (j < n && line[j] != ' ' && line[j] != '\t' && line[j] != '\r' && line[j] != '\n') ++j;
        toks.push_back(line.substr(i, j - i));
        i = j;
    }
    return toks;
}

/// Read logical lines from a BLIF file, merging backslash (`\`) line continuations and
/// stripping `#` comments.
std::vector<std::string> read_blif_lines(const std::filesystem::path& path) {
    std::ifstream is(path);
    std::vector<std::string> out;
    if (!is) return out;
    std::string raw, acc;
    while (std::getline(is, raw)) {
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        if (auto hash = raw.find('#'); hash != std::string::npos) raw.resize(hash);
        // Trim trailing spaces to detect line continuation '\'.
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.pop_back();
        if (!raw.empty() && raw.back() == '\\') {
            raw.pop_back();
            acc += raw;
            acc.push_back(' ');
            continue;
        }
        acc += raw;
        if (!acc.empty()) {
            // Skip pure-whitespace lines.
            bool any_nonws = false;
            for (char c : acc) {
                if (c != ' ' && c != '\t') { any_nonws = true; break; }
            }
            if (any_nonws) out.push_back(std::move(acc));
        }
        acc.clear();
    }
    if (!acc.empty()) out.push_back(std::move(acc));
    return out;
}

bool import_mapped_blif(const std::filesystem::path& blif_path,
                        ir::Module& mod,
                        const std::vector<SigBit>& pi_sigbits,
                        size_t num_pos,
                        const LibertyLibrary& lib,
                        AbcMapResult& res) {
    auto lines = read_blif_lines(blif_path);
    if (lines.empty()) {
        res.error = "abc_bridge: mapped BLIF output is empty or unreadable";
        return false;
    }

    // Find smallest INV cell in case `.names` has an inverter or `__neo_virt_buf__` fallback.
    const LibertyCell* inv_cell = nullptr;
    for (const auto& c : lib.cells) {
        if (c.dont_use || c.is_sequential || c.is_clock_gate || c.is_macro) continue;
        auto ins = c.comb_input_names();
        auto tt  = c.comb_truth_table();
        if (ins.size() == 1 && tt && *tt == 0x5555u) {
            if (!inv_cell || c.area + 1e-6 < inv_cell->area ||
                (std::abs(c.area - inv_cell->area) <= 1e-6 &&
                 c.typical_delay(0.005) < inv_cell->typical_delay(0.005))) {
                inv_cell = &c;
            }
        }
    }

    struct ParsedGate {
        std::string cell_name;
        std::vector<std::pair<std::string, std::string>> pin_nets;
    };
    std::vector<ParsedGate> gates;
    std::unordered_map<std::string, std::string> buf_alias;
    std::unordered_map<std::string, Bit> const_net;
    std::vector<std::pair<std::string, std::string>> inv_edges; // (in_net, out_net)

    for (size_t li = 0; li < lines.size(); ++li) {
        auto toks = split_ws(lines[li]);
        if (toks.empty()) continue;
        const std::string& kw = toks[0];
        if (kw == ".model" || kw == ".inputs" || kw == ".outputs" || kw == ".end") continue;

        if (kw == ".gate" && toks.size() >= 2) {
            const std::string& cname = toks[1];
            if (cname == "__neo_const0__" || cname == "__neo_const1__") {
                for (size_t k = 2; k < toks.size(); ++k) {
                    auto eq = toks[k].find('=');
                    if (eq != std::string::npos) {
                        const_net[toks[k].substr(eq + 1)] =
                            (cname == "__neo_const1__") ? Bit::One : Bit::Zero;
                    }
                }
                continue;
            }
            ParsedGate g;
            g.cell_name = cname;
            for (size_t k = 2; k < toks.size(); ++k) {
                auto eq = toks[k].find('=');
                if (eq != std::string::npos) {
                    g.pin_nets.emplace_back(toks[k].substr(0, eq), toks[k].substr(eq + 1));
                }
            }
            gates.push_back(std::move(g));
        } else if (kw == ".names") {
            // Collect optional truth-table cube lines following `.names`.
            std::vector<std::string> cubes;
            while (li + 1 < lines.size() && !lines[li + 1].empty() && lines[li + 1][0] != '.') {
                cubes.push_back(lines[++li]);
            }
            if (toks.size() == 2) {
                // 0-input constant net.
                bool is_one = (!cubes.empty() && split_ws(cubes[0]).size() == 1 &&
                               split_ws(cubes[0])[0] == "1");
                const_net[toks[1]] = is_one ? Bit::One : Bit::Zero;
            } else if (toks.size() == 3) {
                // 1-input buffer or inverter.
                const std::string& in_n  = toks[1];
                const std::string& out_n = toks[2];
                if (cubes.empty()) {
                    const_net[out_n] = Bit::Zero;
                } else {
                    auto ct = split_ws(cubes[0]);
                    if (ct.size() >= 2 && ct[0] == "1" && ct[1] == "1") {
                        buf_alias[out_n] = in_n;
                    } else if (ct.size() >= 2 && ct[0] == "0" && ct[1] == "1") {
                        inv_edges.emplace_back(in_n, out_n);
                    } else {
                        const_net[out_n] = Bit::Zero;
                    }
                }
            }
        }
    }

    // Bind PI names `pi<i>` -> original SigBit.
    std::unordered_map<std::string, SigBit> net_to_bit;
    net_to_bit.reserve(pi_sigbits.size() + gates.size() + num_pos + 16);
    for (size_t i = 0; i < pi_sigbits.size(); ++i) {
        net_to_bit["pi" + std::to_string(i)] = pi_sigbits[i];
    }

    // Resolve alias chains (e.g. `po42 -> new_n123` or `po42 -> pi7` or `po42 -> const0`).
    auto canonical_net = [&](std::string name) -> std::string {
        for (int depth = 0; depth < 64; ++depth) {
            auto it = buf_alias.find(name);
            if (it == buf_alias.end() || it->second == name) break;
            name = it->second;
        }
        return name;
    };

    auto get_bit = [&](const std::string& raw_name) -> SigBit {
        const std::string name = canonical_net(raw_name);
        if (auto cit = const_net.find(name); cit != const_net.end()) {
            return SigBit::from_const(cit->second);
        }
        if (auto it = net_to_bit.find(name); it != net_to_bit.end()) {
            return it->second;
        }
        WireId w = mod.add_temp_wire("abc", 1);
        SigBit sb = SigBit::from_wire(w, 0);
        net_to_bit.emplace(name, sb);
        return sb;
    };

    // Emit `.names` inverters (rare, only when ABC emits a bare `.names` inverter).
    for (const auto& [in_n, out_n] : inv_edges) {
        if (!inv_cell || !inv_cell->primary_output()) {
            res.error = "abc_bridge: library missing inverter for BLIF .names inverter";
            return false;
        }
        const auto ins = inv_cell->comb_input_names();
        SigBit in_b  = get_bit(in_n);
        SigBit out_b = get_bit(out_n);
        mod.add_anon_cell("inv", CellKind::TargetCell,
                          {{ins[0], SigSpec(in_b)}, {inv_cell->primary_output()->name, SigSpec(out_b)}},
                          {}, inv_cell->name);
        ++res.mapped_comb_cells;
        res.mapped_area += inv_cell->area;
    }

    // Emit all `.gate` standard cells.
    for (const auto& g : gates) {
        if (g.cell_name == "__neo_virt_buf__") {
            if (!inv_cell || !inv_cell->primary_output()) {
                res.error = "abc_bridge: library missing inverter for virtual buffer";
                return false;
            }
            SigBit in_b, out_b;
            for (const auto& [pn, nn] : g.pin_nets) {
                if (pn == "I") in_b = get_bit(nn);
                else out_b = get_bit(nn);
            }
            const auto ins = inv_cell->comb_input_names();
            WireId mid = mod.add_temp_wire("abc", 1);
            mod.add_anon_cell("inv", CellKind::TargetCell,
                              {{ins[0], SigSpec(in_b)}, {inv_cell->primary_output()->name, mod.wire_sig(mid)}},
                              {}, inv_cell->name);
            mod.add_anon_cell("inv", CellKind::TargetCell,
                              {{ins[0], mod.wire_sig(mid)}, {inv_cell->primary_output()->name, SigSpec(out_b)}},
                              {}, inv_cell->name);
            res.mapped_comb_cells += 2;
            res.mapped_area += inv_cell->area * 2.0;
            continue;
        }

        const LibertyCell* lc = lib.find_cell(g.cell_name);
        if (!lc) {
            res.error = "abc_bridge: mapped BLIF references unknown Liberty cell '" + g.cell_name + "'";
            return false;
        }
        std::map<std::string, SigSpec> ports;
        for (const auto& [pn, nn] : g.pin_nets) {
            ports[pn] = SigSpec(get_bit(nn));
        }
        mod.add_anon_cell("cell", CellKind::TargetCell, std::move(ports), {}, lc->name);
        ++res.mapped_comb_cells;
        res.mapped_area += lc->area;
    }

    res.po_drivers.resize(num_pos, SigBit::from_const(Bit::Zero));
    for (size_t j = 0; j < num_pos; ++j) {
        res.po_drivers[j] = get_bit("po" + std::to_string(j));
    }
    return true;
}

} // namespace

std::string find_abc_binary(const std::string& explicit_path) {
    namespace fs = std::filesystem;
    if (!explicit_path.empty() && is_executable_file(explicit_path)) {
        return explicit_path;
    }
    if (const char* env_p = std::getenv("NEO_ABC_BIN"); env_p && env_p[0] != '\0') {
        if (is_executable_file(env_p)) return env_p;
    }
#ifdef NEO_DEFAULT_ABC_BIN
    if (is_executable_file(NEO_DEFAULT_ABC_BIN)) {
        return NEO_DEFAULT_ABC_BIN;
    }
#endif
    // Check common relative build paths and PATH.
    for (const char* rel : {"./build/neo-abc", "./neo-abc", "../build/neo-abc"}) {
        if (is_executable_file(rel)) return fs::absolute(rel).string();
    }
    if (const char* path_env = std::getenv("PATH")) {
        std::stringstream ss(path_env);
        std::string dir;
        while (std::getline(ss, dir, ':')) {
            if (dir.empty()) continue;
            for (const char* name : {"neo-abc", "yosys-abc", "abc"}) {
                fs::path cand = fs::path(dir) / name;
                if (is_executable_file(cand)) return cand.string();
            }
        }
    }
    return {};
}

AbcMapResult run_abc_opt_and_map(ir::Module& mod,
                                 const aig::Aig& aig,
                                 const std::vector<ir::SigBit>& pi_sigbits,
                                 const std::vector<double>& pi_arrivals_ns,
                                 const std::vector<double>& po_required_ns,
                                 const LibertyLibrary& lib,
                                 const AbcMapConfig& cfg) {
    namespace fs = std::filesystem;
    AbcMapResult res;

    const std::string abc_bin = find_abc_binary(cfg.abc_bin);
    if (abc_bin.empty()) {
        res.error = "abc_bridge: ABC binary not found";
        return res;
    }

    // Trivial empty AIG (all constant/wire POs): handle without spawning ABC.
    if (aig.num_ands() == 0) {
        res.po_drivers.resize(aig.pos().size(), SigBit::from_const(Bit::Zero));
        const LibertyCell* inv_cell = nullptr;
        for (const auto& c : lib.cells) {
            if (c.dont_use || c.is_sequential || c.is_clock_gate || c.is_macro) continue;
            auto ins = c.comb_input_names();
            auto tt  = c.comb_truth_table();
            if (ins.size() == 1 && tt && *tt == 0x5555u) {
                if (!inv_cell || c.area < inv_cell->area) inv_cell = &c;
            }
        }
        std::unordered_map<uint32_t, size_t> pi_idx;
        for (size_t i = 0; i < aig.pis().size(); ++i) pi_idx[aig.pis()[i]] = i;
        std::unordered_map<size_t, SigBit> inv_memo;
        for (size_t j = 0; j < aig.pos().size(); ++j) {
            AigLit po = aig.pos()[j];
            uint32_t v = aig_var(po);
            bool neg   = aig_is_neg(po);
            if (v == 0) {
                res.po_drivers[j] = SigBit::from_const(neg ? Bit::One : Bit::Zero);
            } else {
                size_t idx = pi_idx[v];
                if (!neg) {
                    res.po_drivers[j] = pi_sigbits[idx];
                } else {
                    auto it = inv_memo.find(idx);
                    if (it != inv_memo.end()) {
                        res.po_drivers[j] = it->second;
                    } else if (inv_cell && inv_cell->primary_output()) {
                        auto ins = inv_cell->comb_input_names();
                        WireId yw = mod.add_temp_wire("abc", 1);
                        mod.add_anon_cell("inv", CellKind::TargetCell,
                                          {{ins[0], SigSpec(pi_sigbits[idx])},
                                           {inv_cell->primary_output()->name, mod.wire_sig(yw)}},
                                          {}, inv_cell->name);
                        ++res.mapped_comb_cells;
                        res.mapped_area += inv_cell->area;
                        SigBit sb = SigBit::from_wire(yw, 0);
                        inv_memo[idx] = sb;
                        res.po_drivers[j] = sb;
                    }
                }
            }
        }
        res.ok = true;
        return res;
    }

    const uint64_t seq = g_abc_run_seq.fetch_add(1);
#ifndef _WIN32
    const uint64_t pid = static_cast<uint64_t>(::getpid());
#else
    const uint64_t pid = 0;
#endif
    const fs::path work_dir =
        fs::temp_directory_path() / ("neo_abc_" + std::to_string(pid) + "_" + std::to_string(seq));
    std::error_code ec;
    fs::create_directories(work_dir, ec);

    auto cleanup = [&]() {
        if (!cfg.keep_temp_files) {
            std::error_code cec;
            fs::remove_all(work_dir, cec);
        }
    };

    const fs::path aig_path    = work_dir / "in.aig";
    const fs::path genlib_path = work_dir / "lib.genlib";
    const fs::path constr_path = work_dir / "timing.constr";
    const fs::path blif_path   = work_dir / "mapped.blif";
    const fs::path blif2_path  = work_dir / "mapped2.blif";
    const fs::path script_path = work_dir / "run.abc";
    const fs::path log_path    = work_dir / "abc.log";

    if (!write_binary_aiger(aig_path, aig)) {
        res.error = "abc_bridge: failed to write binary AIGER";
        cleanup();
        return res;
    }
    uint32_t num_genlib_gates = 0;
    if (!write_genlib(genlib_path, lib, &num_genlib_gates, cfg.fast_cells_only)) {
        res.error = "abc_bridge: failed to write .genlib";
        cleanup();
        return res;
    }
    // ABC `.genlib` delay excludes flop clk-to-Q, setup, and high-fanout WLM RC (~1.35-1.45x
    // ratio vs PrimeTime signoff); 0.65 headroom keeps `&nf -D` from relaxing critical cones
    // into deep serial chains while avoiding global `-D` relaxation on tight clocks.
    constexpr double kDelayMarginDefault        = 0.65; // ~1.4x PT-to-genlib headroom for default mapping
    constexpr double kDelayMarginBalancedFast   = 0.65; // matching headroom for critical cones
    constexpr double kDelayMarginAreaAggressive = 0.95; // 5% ceiling keeps non-critical cones safe
    double delay_margin = kDelayMarginDefault;
    if (cfg.delay_margin_override > 0.0) {
        delay_margin = cfg.delay_margin_override;
    } else if (cfg.high_effort) {
        if (cfg.effort_mode == AbcEffortMode::BalancedFast) {
            delay_margin = kDelayMarginBalancedFast;
        } else if (cfg.effort_mode == AbcEffortMode::AreaAggressive) {
            delay_margin = kDelayMarginAreaAggressive;
        }
    }
    if (!write_constr(constr_path, pi_arrivals_ns, po_required_ns, cfg.target_delay_ns, delay_margin)) {
        res.error = "abc_bridge: failed to write .constr";
        cleanup();
        return res;
    }

    // Measure combinational AIG logic depth in O(N) so choice generation adapts generically:
    //   - Ultra-deep combinational cones (> 100 AIG AND-levels, e.g. wide fused multiply-add /
    //     divider datapaths): use `&synch2 -f`, which preserves a balanced minimum-depth snapshot
    //     so critical paths never deepen under DAG rewriting.
    //   - Standard pipelined RTL (<= 100 AIG AND-levels): use `&dch -f`, whose `dc2` snapshots
    //     and 10x higher SAT conflict limit (-C 1000 vs -C 100) deliver ~4-5% lower comb area.
    uint32_t max_aig_level = 0;
    {
        std::vector<uint32_t> lvl(aig.num_nodes(), 0);
        for (uint32_t v = 1; v < aig.num_nodes(); ++v) {
            const AigNode& nd = aig.node(v);
            if (!nd.is_and()) continue;
            const uint32_t d = std::max(lvl[aig_var(nd.left)], lvl[aig_var(nd.right)]) + 1u;
            lvl[v] = d;
            if (d > max_aig_level) max_aig_level = d;
        }
    }

    // Build adaptive GIA structural-choice ABC script (zero dependency on `abc.rc`!):
    //   - Fast probe (`!high_effort`, Pass-1 adder/endpoint slack estimation): skips choices and
    //     uses compact `&nf -C 8 -F 1 -A 1` (~10x faster on 1,000-cell foundry libraries).
    //   - Production (`high_effort`, Pass-2):
    //       * Choice engine: `&synch2 -f` for deep AIGs (>100 levels), `&dch -f` otherwise.
    //       * Cut/round budget: `-C 24 -F 6 -A 4 -p` on compact libraries (<= 180 filtered genlib
    //         gates) for maximum area recovery; `-C 16 -F 4 -A 2 -p` on large foundry libraries
    //         (> 180 filtered genlib gates) to avoid 2x runtime blowup with <0.1% area delta.
    constexpr uint32_t kDeepAigLevelThresh      = 100u; // AIG AND-level threshold for depth-safe &synch2
    constexpr uint32_t kLargeGenlibGateThresh   = 180u; // filtered .genlib gate count for fast -C 16 budget
    constexpr int kNfProbeCutLimit              = 8;    // fast Pass-1 probe cut budget
    constexpr int kNfProbeAreaFlowRounds        = 1;    // single Pass-1 area-flow round
    constexpr int kNfProbeExactAreaRounds       = 1;    // single Pass-1 exact-area round
    constexpr int kNfCompactLibCutLimit         = 24;   // wider cut budget for compact stdcell libs
    constexpr int kNfCompactLibAreaFlowRounds   = 6;    // extra area-flow rounds on compact libs
    constexpr int kNfCompactLibExactAreaRounds  = 4;    // extra exact-area rounds on compact libs
    constexpr int kNfLargeLibCutLimit           = 16;   // ABC default cut budget for 1k-cell foundry libs
    constexpr int kNfLargeLibAreaFlowRounds     = 4;    // ABC default area-flow rounds on large libs
    constexpr int kNfLargeLibExactAreaRounds    = 2;    // ABC default exact-area rounds on large libs

    const bool is_deep_aig  = (max_aig_level > kDeepAigLevelThresh);
    const bool is_large_lib = (num_genlib_gates > kLargeGenlibGateThresh);
    // Run a second `&dsdb; &sopb; &synch2 -f` delay-restructuring snapshot inside the same ABC
    // session and import whichever `.blif` strictly wins under ABC's exact `.constr` (delay, area).
    // Bounded to >= 20 AIG levels and <= 50k ANDs so trivial cones and 280k-cell SoCs stay fast.
    constexpr uint32_t kMinDelayBalLevel  = 20u;
    constexpr uint32_t kMaxDelayBalAnds   = 50000u;
    const bool run_delay_bal_snapshot =
        cfg.high_effort && cfg.effort_mode != AbcEffortMode::AreaAggressive &&
        cfg.target_delay_ns > 0.0 &&
        (cfg.fast_cells_only || max_aig_level >= kMinDelayBalLevel) &&
        aig.num_ands() <= kMaxDelayBalAnds;

    const int prod_c = is_large_lib ? kNfLargeLibCutLimit        : kNfCompactLibCutLimit;
    const int prod_f = is_large_lib ? kNfLargeLibAreaFlowRounds  : kNfCompactLibAreaFlowRounds;
    const int prod_a = is_large_lib ? kNfLargeLibExactAreaRounds : kNfCompactLibExactAreaRounds;
    const int nf_c   = cfg.high_effort ? prod_c : kNfProbeCutLimit;
    const int nf_f   = cfg.high_effort ? prod_f : kNfProbeAreaFlowRounds;
    const int nf_a   = cfg.high_effort ? prod_a : kNfProbeExactAreaRounds;

    auto emit_nf_cmd = [&](std::ostream& sc) {
        if (cfg.target_delay_ns > 0.0) {
            const double target_ps = cfg.target_delay_ns * 1000.0 * delay_margin;
            // Allow 6% delay relaxation (`-R 6`) during global high-effort mapping (not
            // critical-window fast remap) so designs whose min `.genlib` delay exceeds `-D`
            // still keep area-recovery headroom (preserving compact MUX2N/AOI22 cells instead
            // of shattering them into 2x more ND2/OAI21 gates at 0 ps slack).
            constexpr int kNfDelayRelaxPct = 6;
            sc << std::fixed << std::setprecision(1)
               << "&nf -D " << target_ps
               << " -C " << nf_c
               << " -F " << nf_f
               << " -A " << nf_a;
            if (cfg.high_effort && !cfg.fast_cells_only) {
                sc << " -R " << kNfDelayRelaxPct;
            }
            sc << (cfg.high_effort ? " -p -v\n" : "\n");
        } else {
            sc << "&nf -C " << nf_c
               << " -F " << nf_f
               << " -A " << nf_a
               << (cfg.high_effort ? " -p\n" : "\n");
        }
    };

    {
        std::ofstream sc(script_path);
        sc << "read_genlib " << genlib_path.string() << "\n";
        sc << "read_aiger " << aig_path.string() << "\n";
        sc << "strash\n";
        sc << "balance\n";
        if (cfg.high_effort && cfg.effort_mode == AbcEffortMode::AreaAggressive) {
            // Multi-pass AIG compaction (`resyn2` + `resub -K 8`) safe on positive-slack cones.
            sc << "rewrite\n";
            sc << "refactor\n";
            sc << "balance\n";
            sc << "rewrite\n";
            sc << "resub -K 8\n";
            sc << "rewrite -z\n";
            sc << "balance\n";
            sc << "refactor -z\n";
            sc << "rewrite -z\n";
            sc << "balance\n";
        }
        sc << "print_stats\n";
        sc << "read_constr -n " << constr_path.string() << "\n";
        sc << "&get -n\n";
        if (cfg.high_effort) {
            if (cfg.effort_mode == AbcEffortMode::AreaAggressive) {
                sc << "&dc2\n";
                sc << "&syn2 -R 30\n";
                if (cfg.use_choices) sc << "&dch\n";
            } else {
                if (cfg.use_choices) sc << (is_deep_aig ? "&synch2 -f\n" : "&dch -f\n");
            }
        }
        emit_nf_cmd(sc);
        sc << "&put\n";
        sc << "write_blif " << blif_path.string() << "\n";

        if (run_delay_bal_snapshot) {
            // Snapshot 2: DSD + SOP delay-balanced restructuring on the same AIG + constraints.
            sc << "echo __NEO_SNAP2__\n";
            sc << "read_aiger " << aig_path.string() << "\n";
            sc << "strash\n";
            sc << "balance\n";
            sc << "read_constr -n " << constr_path.string() << "\n";
            sc << "&get -n\n";
            sc << "&dsdb\n";
            sc << "&sopb\n";
            if (cfg.use_choices) sc << "&synch2 -f\n";
            emit_nf_cmd(sc);
            sc << "&put\n";
            sc << "write_blif " << blif2_path.string() << "\n";
        }
    }

    const std::string cmd = shell_quote(abc_bin) + " -F " + shell_quote(script_path.string()) +
                            " > " + shell_quote(log_path.string()) + " 2>&1";
    const int rc = std::system(cmd.c_str());
    if (rc != 0 || !fs::exists(blif_path)) {
        std::string snippet;
        std::ifstream lg(log_path);
        std::string line;
        int cnt = 0;
        while (std::getline(lg, line) && cnt < 20) {
            snippet += line + "\n";
            ++cnt;
        }
        res.error = "abc_bridge: ABC exited with code " + std::to_string(rc) +
                    (snippet.empty() ? "" : ("\n" + snippet));
        cleanup();
        return res;
    }

    // Parse post-opt AIG AND count from `print_stats` (`and = NNNNN`) and optional `&nf -v`
    // delay/area summary for Snapshot 1 (and Snapshot 2 if enabled) to pick the strictly
    // better mapped BLIF.
    fs::path chosen_blif = blif_path;
    bool picked_snap2    = false;
    {
        auto parse_delay_area = [](const std::string& line, double& d_out, double& a_out) -> bool {
            auto dp = line.find("Delay =");
            auto ap = line.find("Area =");
            if (dp == std::string::npos || ap == std::string::npos) return false;
            std::istringstream iss_d(line.substr(dp + 7));
            std::istringstream iss_a(line.substr(ap + 6));
            return static_cast<bool>(iss_d >> d_out) && static_cast<bool>(iss_a >> a_out);
        };
        std::ifstream lg(log_path);
        std::string line;
        std::string ela[2];
        std::string warn[2];
        int snap = 0;
        while (std::getline(lg, line)) {
            if (line.find("__NEO_SNAP2__") != std::string::npos) {
                snap = 1;
                continue;
            }
            if (snap == 0) {
                auto pos = line.find("and =");
                if (pos != std::string::npos) {
                    std::istringstream iss(line.substr(pos + 5));
                    uint32_t ands = 0;
                    if (iss >> ands) res.aig_ands_after = ands;
                }
            }
            if (line.find("Ela   :") != std::string::npos || line.find("Delay :") != std::string::npos) {
                ela[snap] = line;
            }
            if (line.find("Warning: Relaxing") != std::string::npos) {
                warn[snap] = line;
            }
        }
        if (run_delay_bal_snapshot && fs::exists(blif2_path) && !ela[0].empty() && !ela[1].empty()) {
            double d1 = 0.0, a1 = 0.0, d2 = 0.0, a2 = 0.0;
            if (parse_delay_area(ela[0], d1, a1) && parse_delay_area(ela[1], d2, a2)) {
                // Prefer Snapshot 2 (`&dsdb; &sopb; &synch2`) when it improves mapped delay by
                // > 3 ps without excessive area blowup (<= 1.25x), or ties delay with less area.
                constexpr double kSnap2MinDelayWinPs = 3.0;
                constexpr double kSnap2MaxAreaRatio  = 1.25;
                if ((d2 + kSnap2MinDelayWinPs < d1 && a2 <= a1 * kSnap2MaxAreaRatio) ||
                    (std::abs(d2 - d1) <= 1.0 && a2 < a1)) {
                    chosen_blif  = blif2_path;
                    picked_snap2 = true;
                }
            }
        }
        const int win = picked_snap2 ? 1 : 0;
        if (cfg.high_effort && !ela[win].empty()) {
            std::cerr << "[ABC] "
                      << (picked_snap2 ? "&dsdb+&sopb+&synch2" : (is_deep_aig ? "&synch2" : "&dch"))
                      << " max_lvl=" << max_aig_level
                      << " | " << ela[win]
                      << (warn[win].empty() ? "" : (" | " + warn[win])) << "\n";
        }
    }

    if (!import_mapped_blif(chosen_blif, mod, pi_sigbits, aig.pos().size(), lib, res)) {
        cleanup();
        return res;
    }

    cleanup();
    res.ok = true;
    return res;
}

} // namespace neo::tech
