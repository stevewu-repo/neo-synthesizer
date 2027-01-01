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

#include "neo/formal/sat_solver.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace neo::formal {

namespace {

/// Compact MiniSat-style CDCL SAT solver:
/// - 2-watched literals
/// - 1-UIP conflict-driven clause learning
/// - VSIDS variable selection heuristic
/// - Geometric restarts
class CdclSolver final : public ISatSolver {
public:
    Lit new_var() override {
        const uint32_t v = num_vars_++;
        assigns_.push_back(kUndef);
        level_.push_back(0);
        reason_.push_back(kNoReason);
        activity_.push_back(0.0);
        phase_.push_back(false);
        watches_.emplace_back(); // positive lit (2*v)
        watches_.emplace_back(); // negative lit (2*v + 1)
        return static_cast<Lit>(v + 1);
    }

    void add_clause(const std::vector<Lit>& lits) override {
        if (!ok_) return;
        backtrack(0);
        std::vector<uint32_t> cl;
        cl.reserve(lits.size());
        for (Lit l : lits) {
            if (l == 0) continue;
            const uint32_t v = static_cast<uint32_t>(std::abs(l) - 1);
            while (v >= num_vars_) new_var();
            cl.push_back(encode(l));
        }

        // Simplify clause: deduplicate, drop tautologies, drop level-0 false lits.
        std::sort(cl.begin(), cl.end());
        size_t j = 0;
        for (size_t i = 0; i < cl.size(); ++i) {
            uint32_t lit = cl[i];
            if (j > 0 && cl[j - 1] == lit) continue;
            if (j > 0 && cl[j - 1] == (lit ^ 1u)) return; // tautology (x | ~x)
            int8_t val = lit_value(lit);
            if (val == kTrue) return;   // already satisfied at level 0
            if (val == kFalse) continue; // falsified at level 0
            cl[j++] = lit;
        }
        cl.resize(j);

        if (cl.empty()) {
            ok_ = false;
            return;
        }
        if (cl.size() == 1) {
            if (!enqueue(cl[0], kNoReason)) ok_ = false;
            if (propagate() != kNoReason) ok_ = false;
            return;
        }

        const int32_t cid = static_cast<int32_t>(clauses_.size());
        watches_[cl[0] ^ 1u].push_back(cid);
        watches_[cl[1] ^ 1u].push_back(cid);
        clauses_.push_back(std::move(cl));
        ++num_orig_clauses_;
    }

    SatStatus solve(const std::vector<Lit>& assumptions,
                    uint64_t max_conflicts) override {
        if (!ok_) return SatStatus::Unsat;

        // Backtrack to level 0 before starting a fresh solve call.
        backtrack(0);
        if (propagate() != kNoReason) {
            ok_ = false;
            return SatStatus::Unsat;
        }

        std::vector<uint32_t> assumps;
        assumps.reserve(assumptions.size());
        for (Lit l : assumptions) {
            if (l == 0) continue;
            const uint32_t v = static_cast<uint32_t>(std::abs(l) - 1);
            while (v >= num_vars_) new_var();
            assumps.push_back(encode(l));
        }

        uint64_t conflicts = 0;
        uint64_t total_conflicts = 0;
        uint64_t restart_limit = 100;

        while (true) {
            const int32_t confl = propagate();
            if (confl != kNoReason) {
                ++conflicts;
                ++total_conflicts;
                if (decision_level() == 0) {
                    ok_ = false;
                    return SatStatus::Unsat;
                }
                if (max_conflicts > 0 && total_conflicts >= max_conflicts) {
                    backtrack(0);
                    return SatStatus::Unknown;
                }

                std::vector<uint32_t> learnt;
                int32_t bt_level = 0;
                analyze(confl, learnt, bt_level);
                backtrack(bt_level);

                if (learnt.size() == 1) {
                    if (!enqueue(learnt[0], kNoReason)) {
                        ok_ = false;
                        return SatStatus::Unsat;
                    }
                } else {
                    const int32_t cid = static_cast<int32_t>(clauses_.size());
                    watches_[learnt[0] ^ 1u].push_back(cid);
                    watches_[learnt[1] ^ 1u].push_back(cid);
                    clauses_.push_back(std::move(learnt));
                    enqueue(clauses_[cid][0], cid);
                }
                var_inc_ *= (1.0 / 0.95);
            } else {
                // Check restart budget (only above assumption levels).
                if (conflicts >= restart_limit &&
                    decision_level() > static_cast<int32_t>(assumps.size())) {
                    backtrack(0);
                    conflicts = 0;
                    restart_limit = static_cast<uint64_t>(restart_limit * 1.5) + 50;
                }

                // Apply pending assumptions first.
                uint32_t next_lit = UINT32_MAX;
                while (decision_level() < static_cast<int32_t>(assumps.size())) {
                    uint32_t a = assumps[decision_level()];
                    int8_t val = lit_value(a);
                    if (val == kTrue) {
                        trail_lim_.push_back(static_cast<int32_t>(trail_.size()));
                    } else if (val == kFalse) {
                        // Conflicting assumption -> UNSAT under these assumptions.
                        backtrack(0);
                        return SatStatus::Unsat;
                    } else {
                        next_lit = a;
                        break;
                    }
                }

                if (next_lit == UINT32_MAX) {
                    const int32_t dec_var = pick_branch_var();
                    if (dec_var < 0) {
                        // All variables assigned without conflict -> SAT!
                        model_.resize(num_vars_);
                        for (uint32_t v = 0; v < num_vars_; ++v) {
                            model_[v] = (assigns_[v] == kTrue);
                        }
                        backtrack(0);
                        return SatStatus::Sat;
                    }
                    next_lit = (static_cast<uint32_t>(dec_var) << 1u) | (phase_[dec_var] ? 0u : 1u);
                }

                trail_lim_.push_back(static_cast<int32_t>(trail_.size()));
                enqueue(next_lit, kNoReason);
            }
        }
    }

    bool model_value(Lit var) const override {
        const uint32_t v = static_cast<uint32_t>(std::abs(var) - 1);
        if (v >= model_.size()) return false;
        return var > 0 ? model_[v] : !model_[v];
    }

    uint32_t num_vars() const override { return num_vars_; }
    uint32_t num_clauses() const override { return num_orig_clauses_; }

private:
    static constexpr int8_t kUndef = 0;
    static constexpr int8_t kTrue  = 1;
    static constexpr int8_t kFalse = -1;
    static constexpr int32_t kNoReason = -1;

    static uint32_t encode(Lit l) {
        const uint32_t v = static_cast<uint32_t>(std::abs(l) - 1);
        return (v << 1u) | (l < 0 ? 1u : 0u);
    }

    static uint32_t var_of(uint32_t lit) { return lit >> 1u; }
    static bool is_neg(uint32_t lit) { return (lit & 1u) != 0; }

    int8_t lit_value(uint32_t lit) const {
        int8_t v = assigns_[var_of(lit)];
        return is_neg(lit) ? static_cast<int8_t>(-v) : v;
    }

    int32_t decision_level() const { return static_cast<int32_t>(trail_lim_.size()); }

    bool enqueue(uint32_t lit, int32_t reason_cid) {
        int8_t cur = lit_value(lit);
        if (cur != kUndef) return cur == kTrue;
        const uint32_t v = var_of(lit);
        assigns_[v] = is_neg(lit) ? kFalse : kTrue;
        phase_[v]   = !is_neg(lit);
        level_[v]   = decision_level();
        reason_[v]  = reason_cid;
        trail_.push_back(lit);
        return true;
    }

    void backtrack(int32_t target_level) {
        if (decision_level() <= target_level) return;
        const int32_t cut = trail_lim_[target_level];
        for (int32_t i = static_cast<int32_t>(trail_.size()) - 1; i >= cut; --i) {
            const uint32_t v = var_of(trail_[i]);
            assigns_[v] = kUndef;
            reason_[v]  = kNoReason;
        }
        trail_.resize(cut);
        trail_lim_.resize(target_level);
        qhead_ = static_cast<size_t>(cut);
    }

    int32_t propagate() {
        while (qhead_ < trail_.size()) {
            const uint32_t p = trail_[qhead_++];
            auto& ws = watches_[p];
            size_t i = 0, j = 0;
            int32_t confl = kNoReason;

            while (i < ws.size()) {
                const int32_t cid = ws[i++];
                auto& c = clauses_[cid];
                const uint32_t false_lit = p ^ 1u;

                // Ensure false_lit is at c[1].
                if (c[0] == false_lit) std::swap(c[0], c[1]);

                // If c[0] is already true, keep watching.
                if (lit_value(c[0]) == kTrue) {
                    ws[j++] = cid;
                    continue;
                }

                // Look for a new non-false literal to watch.
                bool found_new = false;
                for (size_t k = 2; k < c.size(); ++k) {
                    if (lit_value(c[k]) != kFalse) {
                        std::swap(c[1], c[k]);
                        watches_[c[1] ^ 1u].push_back(cid);
                        found_new = true;
                        break;
                    }
                }
                if (found_new) continue;

                // No replacement watch: clause is unit or conflicting.
                ws[j++] = cid;
                if (lit_value(c[0]) == kFalse) {
                    confl = cid;
                    qhead_ = trail_.size();
                    while (i < ws.size()) ws[j++] = ws[i++];
                    break;
                } else {
                    enqueue(c[0], cid);
                }
            }
            ws.resize(j);
            if (confl != kNoReason) return confl;
        }
        return kNoReason;
    }

    void bump_var(uint32_t v) {
        activity_[v] += var_inc_;
        if (activity_[v] > 1e100) {
            for (double& a : activity_) a *= 1e-100;
            var_inc_ *= 1e-100;
        }
    }

    void analyze(int32_t confl, std::vector<uint32_t>& learnt, int32_t& bt_level) {
        learnt.clear();
        learnt.push_back(0); // placeholder for asserting 1-UIP literal
        std::vector<bool> seen(num_vars_, false);

        int32_t path_c = 0;
        uint32_t p = UINT32_MAX;
        int32_t idx = static_cast<int32_t>(trail_.size()) - 1;
        const int32_t cur_lvl = decision_level();

        do {
            const auto& c = clauses_[confl];
            const size_t start = (p == UINT32_MAX) ? 0 : 1;
            for (size_t i = start; i < c.size(); ++i) {
                const uint32_t q = c[i];
                const uint32_t v = var_of(q);
                if (!seen[v] && level_[v] > 0) {
                    seen[v] = true;
                    bump_var(v);
                    if (level_[v] >= cur_lvl) {
                        ++path_c;
                    } else {
                        learnt.push_back(q);
                    }
                }
            }

            while (!seen[var_of(trail_[idx])]) --idx;
            p = trail_[idx--];
            confl = reason_[var_of(p)];
            seen[var_of(p)] = false;
            --path_c;
        } while (path_c > 0);

        learnt[0] = p ^ 1u;

        // Compute backtrack level and move highest-level literal to learnt[1].
        if (learnt.size() == 1) {
            bt_level = 0;
        } else {
            size_t max_i = 1;
            bt_level = level_[var_of(learnt[1])];
            for (size_t i = 2; i < learnt.size(); ++i) {
                int32_t lvl = level_[var_of(learnt[i])];
                if (lvl > bt_level) {
                    bt_level = lvl;
                    max_i = i;
                }
            }
            std::swap(learnt[1], learnt[max_i]);
        }
    }

    int32_t pick_branch_var() const {
        int32_t best = -1;
        double best_act = -1.0;
        for (uint32_t v = 0; v < num_vars_; ++v) {
            if (assigns_[v] == kUndef && activity_[v] > best_act) {
                best_act = activity_[v];
                best = static_cast<int32_t>(v);
            }
        }
        return best;
    }

    uint32_t num_vars_ = 0;
    uint32_t num_orig_clauses_ = 0;
    bool ok_ = true;

    std::vector<std::vector<uint32_t>> clauses_;
    std::vector<std::vector<int32_t>> watches_;
    std::vector<int8_t> assigns_;
    std::vector<int32_t> level_;
    std::vector<int32_t> reason_;
    std::vector<double> activity_;
    std::vector<bool> phase_;
    std::vector<uint32_t> trail_;
    std::vector<int32_t> trail_lim_;
    size_t qhead_ = 0;
    double var_inc_ = 1.0;
    std::vector<bool> model_;
};

} // namespace

std::unique_ptr<ISatSolver> make_cdcl_solver() {
    return std::make_unique<CdclSolver>();
}

} // namespace neo::formal
