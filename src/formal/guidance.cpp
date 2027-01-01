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

#include "neo/formal/guidance.hpp"

#include <algorithm>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace neo::formal {

std::string flattened_to_hier_path(const std::string& flat_name) {
    std::string out;
    out.reserve(flat_name.size());
    for (size_t i = 0; i < flat_name.size(); ++i) {
        if (i + 1 < flat_name.size() && flat_name[i] == '_' && flat_name[i + 1] == '_') {
            out.push_back('/');
            ++i;
        } else {
            out.push_back(flat_name[i]);
        }
    }
    return out;
}

namespace {

std::string format_rtl_reg_ref(const RegMapEvent& r) {
    if (!r.dim_indices.empty()) {
        std::string s = r.rtl_hier_name + "_reg";
        for (int32_t idx : r.dim_indices) {
            s += "[" + std::to_string(idx) + "]";
        }
        return s;
    }
    if (r.width <= 1) return r.rtl_hier_name + "_reg";
    return r.rtl_hier_name + "_reg[" + std::to_string(r.bit_index) + "]";
}

/// Convert `/` hierarchy separators to `__` (matching `guide_environment { { ungroup_separator __ } }`)
/// so `guide_change_names` operates strictly on flat leaf cell names inside the top design.
std::string hier_to_ungrouped_name(const std::string& hier_name) {
    std::string out;
    out.reserve(hier_name.size() + 16);
    for (char ch : hier_name) {
        if (ch == '/') {
            out += "__";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

} // namespace

void write_svf(std::ostream& os,
               const GuidanceLog& log,
               const ir::Design& design,
               const FormalityOptions& opts) {
    const std::string top = !opts.top_module.empty()
                                ? opts.top_module
                                : (design.top() ? design.top()->name : "top");

    os << "# Neo Synthesizer - Synopsys ASCII SVF Verification Guidance\n";
    os << "# Read in Formality with: set_svf <this_file.svf>\n\n";
    os << "guide\n\n";
    os << "guide_environment { { neo_synthesizer 0.1 } { current_design " << top
       << " } { ungroup_separator __ } }\n\n";

    if (!log.uniquifies.empty()) {
        os << "# Submodule uniquification guidance (parent-before-child)\n";
        std::unordered_set<std::string> seen_uq;
        for (const auto& uq : log.uniquifies) {
            if (uq.instance_path.empty() || uq.unique_name.empty()) continue;
            if (!seen_uq.insert(uq.instance_path).second) continue;
            os << "guide_uniquify -design { " << top << " } { { "
               << uq.instance_path << " " << uq.unique_name << " } }\n";
        }
        os << "\n";
    }

    auto fmt_reg_ref = [](const std::string& hier, uint32_t bit, uint32_t width,
                          const std::vector<int32_t>& dims) {
        std::string s = hier + "_reg";
        if (!dims.empty()) {
            for (int32_t idx : dims) s += "[" + std::to_string(idx) + "]";
        } else if (width > 1) {
            s += "[" + std::to_string(bit) + "]";
        }
        return s;
    };

    // Resolve chained register merges (`A -> B -> R`) and detect masters that were later
    // constant-folded (`OPT-1206`) so followers become `guide_reg_constant` instead of
    // rejected `guide_reg_merging` commands pointing at a removed constant master.
    std::unordered_map<std::string, bool> const_reg_map;
    std::vector<std::pair<std::string, bool>> ordered_const_regs;
    for (const auto& cr : log.const_regs) {
        std::string ref = fmt_reg_ref(cr.rtl_hier_name, cr.bit_index, cr.width, cr.dim_indices);
        if (const_reg_map.emplace(ref, cr.const_val).second) {
            ordered_const_regs.emplace_back(std::move(ref), cr.const_val);
        }
    }

    std::unordered_map<std::string, std::string> merge_parent;
    std::vector<std::pair<std::string, std::string>> raw_merges;
    for (const auto& rm : log.reg_merges) {
        std::string from_ref =
            fmt_reg_ref(rm.from_rtl_hier_name, rm.from_bit_index, rm.from_width, rm.from_dim_indices);
        std::string to_ref =
            fmt_reg_ref(rm.to_rtl_hier_name, rm.to_bit_index, rm.to_width, rm.to_dim_indices);
        if (from_ref == to_ref) continue;
        if (merge_parent.emplace(from_ref, to_ref).second) {
            raw_merges.emplace_back(std::move(from_ref), std::move(to_ref));
        }
    }
    auto find_merge_root = [&](const std::string& start) {
        std::string cur = start;
        std::unordered_set<std::string> seen;
        for (int depth = 0; depth < 64; ++depth) {
            if (!seen.insert(cur).second) break;
            auto it = merge_parent.find(cur);
            if (it == merge_parent.end()) break;
            cur = it->second;
        }
        return cur;
    };

    std::vector<std::pair<std::string, std::string>> resolved_merges;
    for (const auto& [from_ref, _to] : raw_merges) {
        const std::string root = find_merge_root(from_ref);
        if (root == from_ref) continue;
        if (auto cit = const_reg_map.find(root); cit != const_reg_map.end()) {
            // Master was later folded to a constant => promote follower to guide_reg_constant.
            if (const_reg_map.emplace(from_ref, cit->second).second) {
                ordered_const_regs.emplace_back(from_ref, cit->second);
            }
        } else {
            resolved_merges.emplace_back(from_ref, root);
        }
    }

    if (!ordered_const_regs.empty()) {
        os << "# Constant-folded sequential elements\n";
        for (const auto& [reg_ref, cval] : ordered_const_regs) {
            os << "guide_reg_constant -design { " << top << " } { "
               << reg_ref << " } { " << (cval ? "1" : "0")
               << " } -replaced { svfTrue }\n";
        }
        os << "\n";
    }

    if (!log.ungroups.empty()) {
        os << "# Bottom-up hierarchy flattening (ungroup) guidance\n";
        std::unordered_set<std::string> seen_ug;
        for (const auto& u : log.ungroups) {
            const std::string design_name =
                u.parent_module.empty() ? top : u.parent_module;
            const std::string key = design_name + ":" + u.instance_name;
            if (!seen_ug.insert(key).second) continue;
            // Explicit bottom-up ungroup without `-flatten` physically collapses parent
            // design boundaries in Formality so cross-module `guide_reg_merging` succeeds.
            os << "guide_ungroup -cells { " << u.instance_name << " } -design { "
               << design_name << " }\n";
        }
        os << "\n";
    }

    if (!resolved_merges.empty()) {
        os << "# Equivalent / duplicate register merging (OPT-1215)\n";
        for (const auto& [from_ref, to_ref] : resolved_merges) {
            os << "guide_reg_merging -design { " << top << " } -from { "
               << from_ref << " } -to { " << to_ref << " }\n";
        }
        os << "\n";
    }

    if (!log.inv_regs.empty()) {
        std::unordered_set<std::string> seen_inv;
        bool wrote_inv_hdr = false;
        for (const auto& ir_ev : log.inv_regs) {
            const std::string reg_ref =
                fmt_reg_ref(ir_ev.rtl_hier_name, ir_ev.bit_index, ir_ev.width, ir_ev.dim_indices);
            if (!seen_inv.insert(reg_ref).second) continue;
            if (!wrote_inv_hdr) {
                os << "# Sequential output phase inversion (OPT-1208)\n";
                wrote_inv_hdr = true;
            }
            os << "guide_inv_push -design { " << top << " } -register { " << reg_ref << " }\n";
        }
        if (wrote_inv_hdr) os << "\n";
    }

    if (!log.reg_maps.empty()) {
        bool wrote_header = false;
        std::unordered_set<std::string> seen_cn;
        for (const auto& r : log.reg_maps) {
            const std::string old_name = hier_to_ungrouped_name(format_rtl_reg_ref(r));
            if (old_name == r.impl_cell_name) continue;
            if (!seen_cn.insert(old_name).second) continue;
            if (!wrote_header) {
                os << "# Sequential register instance name mapping\n";
                wrote_header = true;
            }
            // Emit one flat guide_change_names per register so Formality accepts each
            // mapping independently without crossing `/` hierarchy boundaries.
            os << "guide_change_names -design { " << top << " } { { cell "
               << old_name << " " << r.impl_cell_name << " } }\n";
        }
        if (wrote_header) os << "\n";
    }

    os << "setup\n";
}

std::string to_svf(const GuidanceLog& log,
                   const ir::Design& design,
                   const FormalityOptions& opts) {
    std::ostringstream oss;
    write_svf(oss, log, design, opts);
    return oss.str();
}

void write_formality_tcl(std::ostream& os,
                         const GuidanceLog& log,
                         const ir::Design& design,
                         const FormalityOptions& opts) {
    const std::string top = !opts.top_module.empty()
                                ? opts.top_module
                                : (design.top() ? design.top()->name : "top");

    os << "# Neo Synthesizer - Synopsys Formality Verification Script\n"
       << "# Run with: fm_shell -f <this_file.tcl>\n\n";

    if (!opts.svf_path.empty()) {
        os << "set_svf \"" << opts.svf_path << "\"\n\n";
    }

    os << "# 1. Load target standard-cell library (convert .lib -> .db if needed in fm_shell)\n";
    if (!opts.liberty_path.empty()) {
        os << "# Source Liberty: " << opts.liberty_path << "\n";
        os << "if {[file exists \"" << opts.liberty_path << "\"]} {\n"
           << "  # Note: Formality typically expects compiled .db; swap path to .db if required.\n"
           << "  # read_db -technology_library \"" << opts.liberty_path << "\"\n"
           << "}\n\n";
    }

    os << "# 2. Load Reference Design (RTL)\n";
    if (!opts.rtl_files.empty()) {
        os << "read_sverilog -r {";
        for (const auto& f : opts.rtl_files) os << " \"" << f << "\"";
        os << " }\n";
    } else {
        os << "# read_sverilog -r { <rtl.sv> }\n";
    }
    os << "set_top r:/WORK/" << top << "\n\n";

    os << "# 3. Load Implementation Design (Neo Synthesized Netlist)\n";
    if (!opts.impl_verilog_path.empty()) {
        os << "read_verilog -i { \"" << opts.impl_verilog_path << "\" }\n";
    } else {
        os << "# read_verilog -i { <netlist.v> }\n";
    }
    os << "set_top i:/WORK/" << top << "\n\n";

    if (!log.reg_maps.empty()) {
        os << "# 4. Explicit register compare-point matching (hierarchy + vector bit mapping)\n";
        for (const auto& r : log.reg_maps) {
            const std::string ref_reg = format_rtl_reg_ref(r);
            os << "set_user_match -type cell -noninverted "
               << "r:/WORK/" << top << "/" << ref_reg << " "
               << "i:/WORK/" << top << "/" << r.impl_cell_name << "\n";
        }
        os << "\n";
    }

    os << "# 5. Match and Verify\n"
       << "match\n"
       << "report_unmatched_points\n"
       << "set verify_status [verify]\n"
       << "report_failing_points\n"
       << "if {!$verify_status} {\n"
       << "  puts \"ERROR: Formality verification FAILED\"\n"
       << "  exit 1\n"
       << "}\n"
       << "puts \"SUCCESS: Formality verification PASSED\"\n"
       << "exit 0\n";
}

std::string to_formality_tcl(const GuidanceLog& log,
                             const ir::Design& design,
                             const FormalityOptions& opts) {
    std::ostringstream oss;
    write_formality_tcl(oss, log, design, opts);
    return oss.str();
}

size_t write_cutpoints_tcl(std::ostream& os,
                           const ir::Design& design,
                           const FormalityOptions& opts) {
    const ir::Module* top_mod = design.top();
    if (!top_mod) return 0;
    const std::string top = !opts.top_module.empty() ? opts.top_module : top_mod->name;

    // Collect post-opt/post-timing_opt `assign <formal_cut_wire>[bit] = <impl_net>` mappings.
    struct CutPair {
        std::string ref_net;
        std::vector<std::string> impl_candidates;
    };
    std::vector<CutPair> pairs;

    // Map (wire_id, bit) -> driving SigBit across all final module connections so
    // chained `assign` aliases resolve all the way to the leaf gate output net.
    std::unordered_map<uint64_t, ir::SigBit> conn_drv;
    auto bit_key = [](ir::WireId w, uint32_t b) -> uint64_t {
        return (static_cast<uint64_t>(w) << 24) | static_cast<uint64_t>(b);
    };
    for (const auto& conn : top_mod->connections) {
        auto lb = conn.lhs.to_bits();
        auto rb = conn.rhs.to_bits();
        for (size_t i = 0; i < lb.size() && i < rb.size(); ++i) {
            if (!lb[i].is_wire()) continue;
            conn_drv[bit_key(*lb[i].wire, lb[i].offset)] = rb[i];
        }
    }
    auto resolve_cut = [&](ir::WireId w, uint32_t b) -> std::optional<ir::SigBit> {
        auto it = conn_drv.find(bit_key(w, b));
        if (it == conn_drv.end()) return std::nullopt;
        ir::SigBit cur = it->second;
        for (int depth = 0; depth < 32 && cur.is_wire(); ++depth) {
            auto nit = conn_drv.find(bit_key(*cur.wire, cur.offset));
            if (nit == conn_drv.end() || nit->second == cur) break;
            cur = nit->second;
        }
        return cur.is_wire() ? std::optional<ir::SigBit>(cur) : std::nullopt;
    };

    auto fmt_sigbit = [&](const ir::SigBit& sb) -> std::string {
        const ir::Wire& w = top_mod->wires[*sb.wire];
        if (w.width <= 1) return w.name;
        return w.name + "[" + std::to_string(sb.offset) + "]";
    };

    for (const auto& w : top_mod->wires) {
        if (!w.formal_cut) continue;
        const std::string rtl_base =
            w.rtl_hier_name.empty() ? flattened_to_hier_path(w.name) : w.rtl_hier_name;
        // Group all vector bits sharing the same leaf driver (e.g. sign-extended [17:15]
        // all driven by the same `_abc_*` net): emit one cutpoint on the lowest bit (matching
        // Formality's REF width), and pass all LHS aliases (highest first, since Formality
        // keeps the last `assign` alias!) plus the RHS leaf driver as candidate IMPL nets.
        std::unordered_map<uint64_t, size_t> drv_to_pair_idx;
        for (uint32_t b = 0; b < w.width; ++b) {
            auto drv_opt = resolve_cut(w.id, b);
            if (!drv_opt) continue;
            const ir::SigBit& drv = *drv_opt;
            const uint64_t dk = bit_key(*drv.wire, drv.offset);
            std::string impl_wire = (w.width <= 1)
                                        ? w.name
                                        : (w.name + "[" + std::to_string(b) + "]");
            auto [it, inserted] = drv_to_pair_idx.emplace(dk, pairs.size());
            if (inserted) {
                std::string ref_net = (w.width <= 1)
                                          ? rtl_base
                                          : (rtl_base + "[" + std::to_string(b) + "]");
                CutPair cp;
                cp.ref_net = std::move(ref_net);
                cp.impl_candidates.push_back(std::move(impl_wire));
                pairs.push_back(std::move(cp));
            } else {
                // Prepend higher alias (e.g. `[17]` before `[16]` before `[15]`).
                pairs[it->second].impl_candidates.insert(
                    pairs[it->second].impl_candidates.begin(), std::move(impl_wire));
            }
        }
        // Append the RHS leaf driver net as final fallback for each pair of this wire.
        for (const auto& [dk, pidx] : drv_to_pair_idx) {
            const ir::WireId dw = static_cast<ir::WireId>(dk >> 24);
            const uint32_t db   = static_cast<uint32_t>(dk & 0xFFFFFFu);
            const std::string drv_name = fmt_sigbit(ir::SigBit::from_wire(dw, db));
            auto& cands = pairs[pidx].impl_candidates;
            if (std::find(cands.begin(), cands.end(), drv_name) == cands.end()) {
                cands.push_back(drv_name);
            }
        }
    }

    os << "# Neo Synthesizer - Sound Arithmetic Cutpoints for Synopsys Formality\n"
       << "# Source this file in setup mode (after set_top on r:/ and i:/, before match).\n"
       << "set neo_cutpoint_pairs [list]\n"
       << "proc neo_add_cutpoint {rnet inets} {\n"
       << "    global neo_cutpoint_pairs\n"
       << "    set used_i \"\"\n"
       << "    foreach inet $inets {\n"
       << "        set ok_i 0\n"
       << "        catch { set ok_i [set_cutpoint $inet] }\n"
       << "        if {$ok_i} {\n"
       << "            set used_i $inet\n"
       << "            break\n"
       << "        }\n"
       << "    }\n"
       << "    if {$used_i ne \"\"} {\n"
       << "        set ok_r 0\n"
       << "        catch { set ok_r [set_cutpoint $rnet] }\n"
       << "        if {$ok_r} {\n"
       << "            catch { set_user_match $rnet $used_i }\n"
       << "            lappend neo_cutpoint_pairs [list $rnet $used_i]\n"
       << "        } else {\n"
       << "            catch { remove_cutpoint $used_i }\n"
       << "        }\n"
       << "    }\n"
       << "}\n\n";

    for (const auto& cp : pairs) {
        os << "neo_add_cutpoint {r:/WORK/" << top << "/" << cp.ref_net << "} {";
        for (size_t i = 0; i < cp.impl_candidates.size(); ++i) {
            if (i > 0) os << " ";
            os << "i:/WORK/" << top << "/" << cp.impl_candidates[i];
        }
        os << "}\n";
    }
    os << "\nputs \"NEO-FM: Registered [llength $neo_cutpoint_pairs] / "
       << pairs.size() << " arithmetic cutpoints\"\n";
    return pairs.size();
}

} // namespace neo::formal
