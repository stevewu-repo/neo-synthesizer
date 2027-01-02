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

#include "neo/tech/liberty.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace neo::tech {

// ============================================================================
// BoolExpr Copy, Evaluation, and Parser
// ============================================================================

BoolExpr::BoolExpr(const BoolExpr& other)
    : kind(other.kind),
      var(other.var),
      left(other.left ? std::make_unique<BoolExpr>(*other.left) : nullptr),
      right(other.right ? std::make_unique<BoolExpr>(*other.right) : nullptr) {}

BoolExpr& BoolExpr::operator=(const BoolExpr& other) {
    if (this != &other) {
        kind  = other.kind;
        var   = other.var;
        left  = other.left ? std::make_unique<BoolExpr>(*other.left) : nullptr;
        right = other.right ? std::make_unique<BoolExpr>(*other.right) : nullptr;
    }
    return *this;
}

bool BoolExpr::eval(const std::map<std::string, bool>& env) const {
    switch (kind) {
        case Kind::Const0: return false;
        case Kind::Const1: return true;
        case Kind::Var: {
            auto it = env.find(var);
            return it != env.end() ? it->second : false;
        }
        case Kind::Not: return !left->eval(env);
        case Kind::And: return left->eval(env) && right->eval(env);
        case Kind::Or:  return left->eval(env) || right->eval(env);
        case Kind::Xor: return left->eval(env) != right->eval(env);
    }
    return false;
}

uint32_t BoolExpr::truth_table_5(const std::vector<std::string>& ordered_inputs) const {
    uint32_t tt = 0;
    std::map<std::string, bool> env;
    const uint32_t limit = (ordered_inputs.size() <= 4) ? 16u : 32u;
    for (uint32_t m = 0; m < limit; ++m) {
        env.clear();
        for (size_t i = 0; i < ordered_inputs.size() && i < 5; ++i) {
            env[ordered_inputs[i]] = ((m >> i) & 1u) != 0;
        }
        if (eval(env)) tt |= (1u << m);
    }
    if (ordered_inputs.size() <= 4) tt |= (tt << 16);
    return tt;
}

uint16_t BoolExpr::truth_table(const std::vector<std::string>& ordered_inputs) const {
    return static_cast<uint16_t>(truth_table_5(ordered_inputs) & 0xFFFFu);
}

// ============================================================================
// NLDM Bilinear Interpolation
// ============================================================================

namespace {

size_t find_bracket(const std::vector<double>& axis, double x, double& t_out) {
    if (axis.size() <= 1) {
        t_out = 0.0;
        return 0;
    }
    if (x <= axis.front()) {
        // Linear extrapolation below first point (clamped gently)
        double span = axis[1] - axis[0];
        t_out = span > 1e-12 ? std::max(-0.5, (x - axis[0]) / span) : 0.0;
        return 0;
    }
    if (x >= axis.back()) {
        // Linear extrapolation above last point so heavy loads scale realistically!
        size_t i = axis.size() - 2;
        double span = axis[i + 1] - axis[i];
        t_out = span > 1e-12 ? (x - axis[i]) / span : 1.0;
        return i;
    }
    auto it = std::upper_bound(axis.begin(), axis.end(), x);
    size_t i = static_cast<size_t>(it - axis.begin()) - 1;
    double span = axis[i + 1] - axis[i];
    t_out = span > 1e-12 ? (x - axis[i]) / span : 0.0;
    return i;
}

} // namespace

double NldmTable::lookup(double input_slew_ns, double load_cap_pf) const {
    if (values.empty()) return 0.0;
    if (index_1.empty()) return values[0];

    double x1 = swap_axes ? load_cap_pf : input_slew_ns;
    double x2 = swap_axes ? input_slew_ns : load_cap_pf;

    const size_t n1 = index_1.size();
    const size_t n2 = index_2.empty() ? 1 : index_2.size();

    if (values.size() < n1 * n2) return values[0];

    double t1 = 0.0;
    size_t i1 = find_bracket(index_1, x1, t1);
    size_t i1_hi = std::min(i1 + 1, n1 - 1);

    if (n2 == 1) {
        double v0 = values[i1];
        double v1 = values[i1_hi];
        return std::max(0.0, v0 + t1 * (v1 - v0));
    }

    double t2 = 0.0;
    size_t i2 = find_bracket(index_2, x2, t2);
    size_t i2_hi = std::min(i2 + 1, n2 - 1);

    double v00 = values[i1 * n2 + i2];
    double v01 = values[i1 * n2 + i2_hi];
    double v10 = values[i1_hi * n2 + i2];
    double v11 = values[i1_hi * n2 + i2_hi];

    double v0 = v00 + t2 * (v01 - v00);
    double v1 = v10 + t2 * (v11 - v10);
    return std::max(0.0, v0 + t1 * (v1 - v0));
}

namespace {

// Recursive-descent parser for Liberty Boolean function syntax:
//   OR:  + or |
//   XOR: ^
//   AND: * or & or implicit adjacency (e.g. "A1 A2")
//   NOT: prefix ! or ~, postfix '
class FuncParser {
public:
    explicit FuncParser(const std::string& s) : s_(s) {}

    std::unique_ptr<BoolExpr> parse() {
        auto e = parse_or();
        skip_ws();
        if (pos_ != s_.size()) return nullptr;
        return e;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    char peek() {
        skip_ws();
        return pos_ < s_.size() ? s_[pos_] : '\0';
    }

    std::unique_ptr<BoolExpr> parse_or() {
        auto lhs = parse_xor();
        if (!lhs) return nullptr;
        while (peek() == '+' || peek() == '|') {
            ++pos_;
            auto rhs = parse_xor();
            if (!rhs) return nullptr;
            auto n = std::make_unique<BoolExpr>(BoolExpr::Kind::Or);
            n->left = std::move(lhs);
            n->right = std::move(rhs);
            lhs = std::move(n);
        }
        return lhs;
    }

    std::unique_ptr<BoolExpr> parse_xor() {
        auto lhs = parse_and();
        if (!lhs) return nullptr;
        while (peek() == '^') {
            ++pos_;
            auto rhs = parse_and();
            if (!rhs) return nullptr;
            auto n = std::make_unique<BoolExpr>(BoolExpr::Kind::Xor);
            n->left = std::move(lhs);
            n->right = std::move(rhs);
            lhs = std::move(n);
        }
        return lhs;
    }

    bool starts_primary(char c) const {
        return c == '(' || c == '!' || c == '~' || c == '_' ||
               std::isalnum(static_cast<unsigned char>(c));
    }

    std::unique_ptr<BoolExpr> parse_and() {
        auto lhs = parse_unary();
        if (!lhs) return nullptr;
        while (true) {
            char c = peek();
            if (c == '*' || c == '&') {
                ++pos_;
            } else if (!starts_primary(c)) {
                break;
            }
            auto rhs = parse_unary();
            if (!rhs) return nullptr;
            auto n = std::make_unique<BoolExpr>(BoolExpr::Kind::And);
            n->left = std::move(lhs);
            n->right = std::move(rhs);
            lhs = std::move(n);
        }
        return lhs;
    }

    std::unique_ptr<BoolExpr> parse_unary() {
        char c = peek();
        if (c == '!' || c == '~') {
            ++pos_;
            auto sub = parse_unary();
            if (!sub) return nullptr;
            auto n = std::make_unique<BoolExpr>(BoolExpr::Kind::Not);
            n->left = std::move(sub);
            return n;
        }
        auto base = parse_primary();
        if (!base) return nullptr;
        while (peek() == '\'') {
            ++pos_;
            auto n = std::make_unique<BoolExpr>(BoolExpr::Kind::Not);
            n->left = std::move(base);
            base = std::move(n);
        }
        return base;
    }

    std::unique_ptr<BoolExpr> parse_primary() {
        char c = peek();
        if (c == '(') {
            ++pos_;
            auto inner = parse_or();
            if (!inner || peek() != ')') return nullptr;
            ++pos_;
            return inner;
        }
        if (c == '0' && (pos_ + 1 >= s_.size() || !std::isalnum(static_cast<unsigned char>(s_[pos_ + 1])))) {
            ++pos_;
            return std::make_unique<BoolExpr>(BoolExpr::Kind::Const0);
        }
        if (c == '1' && (pos_ + 1 >= s_.size() || !std::isalnum(static_cast<unsigned char>(s_[pos_ + 1])))) {
            ++pos_;
            return std::make_unique<BoolExpr>(BoolExpr::Kind::Const1);
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            size_t start = pos_;
            while (pos_ < s_.size() &&
                   (std::isalnum(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '_' ||
                    s_[pos_] == '[' || s_[pos_] == ']')) {
                ++pos_;
            }
            auto n = std::make_unique<BoolExpr>(BoolExpr::Kind::Var);
            n->var = s_.substr(start, pos_ - start);
            return n;
        }
        return nullptr;
    }

    const std::string& s_;
    size_t pos_ = 0;
};

// ============================================================================
// Fast Streaming Liberty (.lib) Parser (handles 100MB+ foundry libraries)
// ============================================================================

struct TemplateInfo {
    std::string var1;
    std::string var2;
    std::vector<double> index_1;
    std::vector<double> index_2;
    bool swap_axes = false;
    bool var1_is_time = true;
    bool var2_is_time = false;
};

double fast_strtod(std::string_view sv, double fallback = 0.0) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    if (sv.empty()) return fallback;
    char buf[64];
    size_t len = std::min(sv.size(), sizeof(buf) - 1);
    std::copy_n(sv.data(), len, buf);
    buf[len] = '\0';
    char* end = nullptr;
    double v = std::strtod(buf, &end);
    return end == buf ? fallback : v;
}

void parse_number_list(std::string_view sv, std::vector<double>& out) {
    size_t i = 0;
    const size_t n = sv.size();
    while (i < n) {
        while (i < n && (std::isspace(static_cast<unsigned char>(sv[i])) || sv[i] == ',')) ++i;
        if (i >= n) break;
        size_t start = i;
        while (i < n && sv[i] != ',' && !std::isspace(static_cast<unsigned char>(sv[i]))) ++i;
        out.push_back(fast_strtod(sv.substr(start, i - start)));
    }
}

bool parse_bool_sv(std::string_view sv) {
    return sv == "true" || sv == "TRUE" || sv == "1";
}

bool is_simple_ident(std::string_view sv) {
    if (sv.empty()) return false;
    for (char c : sv) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
    }
    return true;
}

void parse_signal_polarity(std::string_view expr_str, std::string& pin_out, bool& active_high) {
    std::string trimmed;
    for (char c : expr_str) {
        if (!std::isspace(static_cast<unsigned char>(c))) trimmed.push_back(c);
    }
    active_high = true;
    while (true) {
        if (trimmed.size() >= 2 && trimmed.front() == '(' && trimmed.back() == ')') {
            trimmed = trimmed.substr(1, trimmed.size() - 2);
            continue;
        }
        if (!trimmed.empty() && (trimmed.front() == '!' || trimmed.front() == '~')) {
            active_high = !active_high;
            trimmed.erase(trimmed.begin());
            continue;
        }
        if (!trimmed.empty() && trimmed.back() == '\'') {
            active_high = !active_high;
            trimmed.pop_back();
            continue;
        }
        break;
    }
    pin_out = trimmed;
}

class StreamLibParser {
public:
    explicit StreamLibParser(std::string_view src) : src_(src), n_(src.size()) {}

    bool parse(LibertyLibrary& lib, std::string* err) {
        skip_ws_comments();
        std::string_view kw = read_ident();
        if (kw != "library") {
            if (err) *err = "expected top-level 'library (...)' group";
            return false;
        }
        auto args = read_paren_args();
        if (!args.empty()) lib.name = args[0];
        if (!consume_char('{')) {
            if (err) *err = "expected '{' after library header";
            return false;
        }

        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') {
                if (pos_ < n_) ++pos_;
                break;
            }
            if (src_[pos_] == ';') { ++pos_; continue; }

            std::string_view name = read_ident();
            if (name.empty()) { ++pos_; continue; }
            skip_ws_comments();

            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (name == "time_unit") {
                    if (val.find("ps") != std::string::npos) lib.time_scale_to_ns = 1e-3;
                    else if (val.find("ns") != std::string::npos) lib.time_scale_to_ns = 1.0;
                } else if (name == "pulling_resistance_unit") {
                    std::string low = val;
                    std::transform(low.begin(), low.end(), low.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    double mult = fast_strtod(low, 1.0);
                    if (low.find("kohm") != std::string::npos) lib.res_scale_to_kohm = mult;
                    else if (low.find("mohm") != std::string::npos) lib.res_scale_to_kohm = mult * 1e-6;
                    else if (low.find("ohm") != std::string::npos) lib.res_scale_to_kohm = mult * 1e-3;
                } else if (name == "default_wire_load") {
                    lib.default_wire_load = val;
                } else if (name == "default_wire_load_mode") {
                    lib.default_wire_load_mode = val;
                } else if (name == "default_wire_load_selection") {
                    lib.default_wire_load_selection = val;
                } else if (name == "nom_voltage") {
                    lib.nom_voltage_v = fast_strtod(val, 1.0);
                } else if (name == "leakage_power_unit") {
                    std::string low = val;
                    std::transform(low.begin(), low.end(), low.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    double mult = fast_strtod(low, 1.0);
                    if (low.find("pw") != std::string::npos) lib.leakage_scale_to_w = mult * 1e-12;
                    else if (low.find("nw") != std::string::npos) lib.leakage_scale_to_w = mult * 1e-9;
                    else if (low.find("uw") != std::string::npos) lib.leakage_scale_to_w = mult * 1e-6;
                    else if (low.find("mw") != std::string::npos) lib.leakage_scale_to_w = mult * 1e-3;
                    else if (low.find("w")  != std::string::npos) lib.leakage_scale_to_w = mult;
                }
                continue;
            }

            if (pos_ < n_ && src_[pos_] == '(') {
                if (name == "cell") {
                    auto cargs = read_paren_args();
                    if (consume_char('{')) {
                        LibertyCell cell;
                        if (!cargs.empty()) cell.name = cargs[0];
                        parse_cell(cell, lib);
                        lib.cells.push_back(std::move(cell));
                    }
                } else if (name == "lu_table_template" || name == "power_lut_template") {
                    auto targs = read_paren_args();
                    if (consume_char('{')) {
                        parse_lu_template(targs.empty() ? std::string{} : targs[0], lib);
                    }
                } else if (name == "capacitive_load_unit") {
                    auto uargs = read_paren_args();
                    skip_optional_semi();
                    if (uargs.size() >= 2) {
                        double mult = fast_strtod(uargs[0], 1.0);
                        std::string unit = uargs[1];
                        std::transform(unit.begin(), unit.end(), unit.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (unit == "ff") lib.cap_scale_to_pf = mult * 1e-3;
                        else if (unit == "pf") lib.cap_scale_to_pf = mult;
                    }
                } else if (name == "wire_load") {
                    auto wargs = read_paren_args();
                    if (consume_char('{')) {
                        WireLoadModel wlm;
                        if (!wargs.empty()) wlm.name = wargs[0];
                        parse_wire_load(wlm);
                        lib.wire_loads.push_back(std::move(wlm));
                    }
                } else if (name == "wire_load_selection") {
                    auto sargs = read_paren_args();
                    if (consume_char('{')) {
                        WireLoadSelection wls;
                        if (!sargs.empty()) wls.name = sargs[0];
                        parse_wire_load_selection(wls);
                        lib.wire_load_selections.push_back(std::move(wls));
                    }
                } else if (name == "operating_conditions") {
                    read_paren_args();
                    if (consume_char('{')) {
                        parse_operating_conditions(lib);
                    }
                } else {
                    // Fast-skip all other top-level groups/attributes (power_lut_template, etc.)
                    skip_paren_and_optional_block();
                }
                continue;
            }
        }
        return true;
    }

private:
    void parse_wire_load(WireLoadModel& wlm) {
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') {
                if (pos_ < n_) ++pos_;
                break;
            }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            if (key.empty()) { ++pos_; continue; }
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "resistance") wlm.resistance = fast_strtod(val, 0.0);
                else if (key == "capacitance") wlm.capacitance = fast_strtod(val, 0.0);
                else if (key == "area") wlm.area = fast_strtod(val, 0.0);
                else if (key == "slope") wlm.slope = fast_strtod(val, 0.0);
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "fanout_length") {
                    auto args = read_paren_args();
                    skip_optional_semi();
                    if (args.size() >= 2) {
                        uint32_t fo = static_cast<uint32_t>(std::max(0.0, fast_strtod(args[0], 0.0)));
                        double len  = fast_strtod(args[1], 0.0);
                        wlm.fanout_length.emplace_back(fo, len);
                    }
                } else {
                    skip_paren_and_optional_block();
                }
            }
        }
        std::sort(wlm.fanout_length.begin(), wlm.fanout_length.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
    }

    void parse_wire_load_selection(WireLoadSelection& wls) {
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') {
                if (pos_ < n_) ++pos_;
                break;
            }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            if (key.empty()) { ++pos_; continue; }
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                read_simple_value();
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "wire_load_from_area") {
                    auto args = read_paren_args();
                    skip_optional_semi();
                    if (args.size() >= 3) {
                        wls.entries.push_back(WireLoadSelection::Entry{
                            fast_strtod(args[0], 0.0),
                            fast_strtod(args[1], 0.0),
                            args[2],
                        });
                    }
                } else {
                    skip_paren_and_optional_block();
                }
            }
        }
    }

    void parse_operating_conditions(LibertyLibrary& lib) {
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') {
                if (pos_ < n_) ++pos_;
                break;
            }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            if (key.empty()) { ++pos_; continue; }
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "tree_type") {
                    if (val.find("worst") != std::string::npos) {
                        lib.default_tree_type = WireTreeType::WorstCase;
                    } else if (val.find("best") != std::string::npos) {
                        lib.default_tree_type = WireTreeType::BestCase;
                    } else {
                        lib.default_tree_type = WireTreeType::Balanced;
                    }
                }
            } else if (pos_ < n_ && src_[pos_] == '(') {
                skip_paren_and_optional_block();
            }
        }
    }

    void skip_ws_comments() {
        while (pos_ < n_) {
            char c = src_[pos_];
            if (std::isspace(static_cast<unsigned char>(c)) || c == '\\') {
                ++pos_;
                continue;
            }
            if (c == '/' && pos_ + 1 < n_) {
                if (src_[pos_ + 1] == '*') {
                    pos_ += 2;
                    while (pos_ + 1 < n_ && !(src_[pos_] == '*' && src_[pos_ + 1] == '/')) ++pos_;
                    pos_ = std::min(pos_ + 2, n_);
                    continue;
                }
                if (src_[pos_ + 1] == '/') {
                    while (pos_ < n_ && src_[pos_] != '\n') ++pos_;
                    continue;
                }
            }
            break;
        }
    }

    bool consume_char(char ch) {
        skip_ws_comments();
        if (pos_ < n_ && src_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    void skip_optional_semi() {
        skip_ws_comments();
        if (pos_ < n_ && src_[pos_] == ';') ++pos_;
    }

    std::string_view read_ident() {
        skip_ws_comments();
        size_t start = pos_;
        while (pos_ < n_) {
            char c = src_[pos_];
            if (std::isspace(static_cast<unsigned char>(c)) ||
                c == '(' || c == ')' || c == '{' || c == '}' ||
                c == ':' || c == ';' || c == ',' || c == '"' || c == '\\') {
                break;
            }
            ++pos_;
        }
        return src_.substr(start, pos_ - start);
    }

    std::string read_quoted_string() {
        std::string out;
        if (pos_ >= n_ || src_[pos_] != '"') return out;
        ++pos_; // '"'
        while (pos_ < n_ && src_[pos_] != '"') {
            if (src_[pos_] == '\\' && pos_ + 1 < n_) {
                ++pos_;
                if (src_[pos_] == '\n' || src_[pos_] == '\r') { ++pos_; continue; }
            }
            out.push_back(src_[pos_++]);
        }
        if (pos_ < n_ && src_[pos_] == '"') ++pos_;
        return out;
    }

    /// Read a simple attribute value up to `;` or `}` (handles expressions like `0.3 * VDD`).
    std::string read_simple_value() {
        skip_ws_comments();
        if (pos_ < n_ && src_[pos_] == '"') {
            std::string s = read_quoted_string();
            skip_optional_semi();
            return s;
        }
        size_t start = pos_;
        while (pos_ < n_ && src_[pos_] != ';' && src_[pos_] != '}' && src_[pos_] != '\n') {
            if (src_[pos_] == '/' && pos_ + 1 < n_ &&
                (src_[pos_ + 1] == '*' || src_[pos_ + 1] == '/')) {
                break;
            }
            ++pos_;
        }
        std::string_view sv = src_.substr(start, pos_ - start);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
        skip_ws_comments();
        if (pos_ < n_ && src_[pos_] == ';') ++pos_;
        return std::string(sv);
    }

    std::vector<std::string> read_paren_args() {
        std::vector<std::string> args;
        if (!consume_char('(')) return args;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == ')') {
                if (pos_ < n_) ++pos_;
                break;
            }
            if (src_[pos_] == ',') { ++pos_; continue; }
            if (src_[pos_] == '"') {
                args.push_back(read_quoted_string());
            } else {
                size_t start = pos_;
                while (pos_ < n_ && src_[pos_] != ',' && src_[pos_] != ')' &&
                       !std::isspace(static_cast<unsigned char>(src_[pos_]))) {
                    ++pos_;
                }
                if (pos_ > start) {
                    args.emplace_back(src_.substr(start, pos_ - start));
                } else {
                    ++pos_;
                }
            }
        }
        return args;
    }

    /// Ultra-fast brace-matching skip for heavy power/CCS/transition blocks.
    void skip_brace_block() {
        int depth = 1;
        while (pos_ < n_ && depth > 0) {
            char c = src_[pos_++];
            if (c == '"') {
                while (pos_ < n_ && src_[pos_] != '"') {
                    if (src_[pos_] == '\\' && pos_ + 1 < n_) ++pos_;
                    ++pos_;
                }
                if (pos_ < n_) ++pos_;
            } else if (c == '/' && pos_ < n_ && src_[pos_] == '*') {
                ++pos_;
                while (pos_ + 1 < n_ && !(src_[pos_] == '*' && src_[pos_ + 1] == '/')) ++pos_;
                pos_ = std::min(pos_ + 2, n_);
            } else if (c == '/' && pos_ < n_ && src_[pos_] == '/') {
                while (pos_ < n_ && src_[pos_] != '\n') ++pos_;
            } else if (c == '{') {
                ++depth;
            } else if (c == '}') {
                --depth;
            }
        }
    }

    void skip_paren_and_optional_block() {
        if (consume_char('(')) {
            int pdepth = 1;
            while (pos_ < n_ && pdepth > 0) {
                char c = src_[pos_++];
                if (c == '"') {
                    while (pos_ < n_ && src_[pos_] != '"') {
                        if (src_[pos_] == '\\' && pos_ + 1 < n_) ++pos_;
                        ++pos_;
                    }
                    if (pos_ < n_) ++pos_;
                } else if (c == '(') ++pdepth;
                else if (c == ')') --pdepth;
            }
        }
        skip_ws_comments();
        if (pos_ < n_ && src_[pos_] == '{') {
            ++pos_;
            skip_brace_block();
        } else if (pos_ < n_ && src_[pos_] == ';') {
            ++pos_;
        }
    }

    void parse_lu_template(const std::string& tname, const LibertyLibrary& lib) {
        TemplateInfo info;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "variable_1") info.var1 = val;
                else if (key == "variable_2") info.var2 = val;
            } else if (pos_ < n_ && src_[pos_] == '(') {
                auto args = read_paren_args();
                skip_optional_semi();
                if (key == "index_1" && !args.empty()) parse_number_list(args[0], info.index_1);
                else if (key == "index_2" && !args.empty()) parse_number_list(args[0], info.index_2);
            } else {
                ++pos_;
            }
        }
        info.var1_is_time = (info.var1.find("capacitance") == std::string::npos);
        info.var2_is_time = (info.var2.find("transition") != std::string::npos);
        if (info.var1.find("capacitance") != std::string::npos) {
            info.swap_axes = true;
            info.var2_is_time = true;
        } else if (info.var1.find("constrained_pin_transition") != std::string::npos &&
                   info.var2.find("related_pin_transition") != std::string::npos) {
            // Constraint templates where index_1 is constrained (data) slew and index_2 is
            // related (clock) slew (e.g. Nangate45 Setup_3_3 / Hold_3_3): swap_axes maps
            // lookup(clk_slew, data_slew) onto (index_1=data_slew, index_2=clk_slew).
            info.swap_axes = true;
        }
        const double s1 = info.var1_is_time ? lib.time_scale_to_ns : lib.cap_scale_to_pf;
        const double s2 = info.var2_is_time ? lib.time_scale_to_ns : lib.cap_scale_to_pf;
        for (double& v : info.index_1) v *= s1;
        for (double& v : info.index_2) v *= s2;
        if (!tname.empty()) templates_[tname] = std::move(info);
    }

    NldmTable parse_nldm_table(const std::string& tname, const LibertyLibrary& lib,
                               bool scale_values_as_time = true) {
        NldmTable tbl;
        bool var1_is_time = true;
        bool var2_is_time = false;
        if (auto it = templates_.find(tname); it != templates_.end()) {
            tbl.swap_axes = it->second.swap_axes;
            tbl.index_1   = it->second.index_1;
            tbl.index_2   = it->second.index_2;
            var1_is_time  = it->second.var1_is_time;
            var2_is_time  = it->second.var2_is_time;
        }
        std::vector<double> local_i1, local_i2;

        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                (void)read_simple_value();
            } else if (pos_ < n_ && src_[pos_] == '(') {
                auto args = read_paren_args();
                skip_optional_semi();
                if (key == "index_1") {
                    for (const auto& a : args) parse_number_list(a, local_i1);
                } else if (key == "index_2") {
                    for (const auto& a : args) parse_number_list(a, local_i2);
                } else if (key == "values") {
                    for (const auto& a : args) parse_number_list(a, tbl.values);
                }
            } else {
                ++pos_;
            }
        }

        if (!local_i1.empty()) {
            double s = var1_is_time ? lib.time_scale_to_ns : lib.cap_scale_to_pf;
            for (double& v : local_i1) v *= s;
            tbl.index_1 = std::move(local_i1);
        }
        if (!local_i2.empty()) {
            double s = var2_is_time ? lib.time_scale_to_ns : lib.cap_scale_to_pf;
            for (double& v : local_i2) v *= s;
            tbl.index_2 = std::move(local_i2);
        }
        if (scale_values_as_time) {
            for (double& v : tbl.values) v *= lib.time_scale_to_ns;
        }
        return tbl;
    }

    PowerArc parse_internal_power(const LibertyLibrary& lib) {
        PowerArc parc;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "related_pin") parc.related_pin = std::move(val);
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "rise_power") {
                    auto args = read_paren_args();
                    if (consume_char('{')) {
                        parc.rise_power = parse_nldm_table(args.empty() ? std::string{} : args[0], lib, false);
                    }
                } else if (key == "fall_power") {
                    auto args = read_paren_args();
                    if (consume_char('{')) {
                        parc.fall_power = parse_nldm_table(args.empty() ? std::string{} : args[0], lib, false);
                    }
                } else {
                    skip_paren_and_optional_block();
                }
            } else {
                ++pos_;
            }
        }
        return parc;
    }

    TimingArc parse_timing(const LibertyLibrary& lib) {
        TimingArc arc;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "related_pin") arc.related_pin = std::move(val);
                else if (key == "timing_type") arc.timing_type = std::move(val);
                else if (key == "timing_sense") {
                    arc.has_timing_sense = true;
                    if (val == "positive_unate") arc.timing_sense = TimingSense::PositiveUnate;
                    else if (val == "negative_unate") arc.timing_sense = TimingSense::NegativeUnate;
                    else arc.timing_sense = TimingSense::NonUnate;
                }
                else if (key == "intrinsic_rise") arc.intrinsic_rise = fast_strtod(val) * lib.time_scale_to_ns;
                else if (key == "intrinsic_fall") arc.intrinsic_fall = fast_strtod(val) * lib.time_scale_to_ns;
                else if (key == "rise_resistance") arc.rise_resistance = fast_strtod(val) * lib.time_scale_to_ns / lib.cap_scale_to_pf;
                else if (key == "fall_resistance") arc.fall_resistance = fast_strtod(val) * lib.time_scale_to_ns / lib.cap_scale_to_pf;
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "cell_rise" || key == "rise_constraint") {
                    auto args = read_paren_args();
                    if (consume_char('{')) {
                        arc.cell_rise = parse_nldm_table(args.empty() ? std::string{} : args[0], lib);
                    }
                } else if (key == "cell_fall" || key == "fall_constraint") {
                    auto args = read_paren_args();
                    if (consume_char('{')) {
                        arc.cell_fall = parse_nldm_table(args.empty() ? std::string{} : args[0], lib);
                    }
                } else if (key == "rise_transition") {
                    auto args = read_paren_args();
                    if (consume_char('{')) {
                        arc.rise_transition = parse_nldm_table(args.empty() ? std::string{} : args[0], lib);
                    }
                } else if (key == "fall_transition") {
                    auto args = read_paren_args();
                    if (consume_char('{')) {
                        arc.fall_transition = parse_nldm_table(args.empty() ? std::string{} : args[0], lib);
                    }
                } else {
                    // Fast-skip CCS output_current_*, ocv_sigma_*, etc.
                    skip_paren_and_optional_block();
                }
            } else {
                ++pos_;
            }
        }
        return arc;
    }

    LibertyPin parse_pin(const std::string& pname, const LibertyLibrary& lib) {
        LibertyPin pin;
        pin.name = pname;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "direction") {
                    if (val == "output") pin.direction = PinDir::Output;
                    else if (val == "inout") pin.direction = PinDir::InOut;
                    else if (val == "internal") pin.direction = PinDir::Internal;
                    else pin.direction = PinDir::Input;
                } else if (key == "capacitance" || key == "rise_capacitance" ||
                           key == "fall_capacitance") {
                    pin.capacitance =
                        std::max(pin.capacitance, fast_strtod(val) * lib.cap_scale_to_pf);
                } else if (key == "max_capacitance") {
                    pin.max_capacitance = fast_strtod(val) * lib.cap_scale_to_pf;
                } else if (key == "clock") {
                    pin.is_clock = parse_bool_sv(val);
                } else if (key == "clock_gate_clock_pin") {
                    pin.is_cg_clock = parse_bool_sv(val);
                    if (pin.is_cg_clock) pin.is_clock = true;
                } else if (key == "clock_gate_enable_pin") {
                    pin.is_cg_enable = parse_bool_sv(val);
                } else if (key == "clock_gate_test_pin") {
                    pin.is_cg_test = parse_bool_sv(val);
                } else if (key == "clock_gate_out_pin") {
                    pin.is_cg_out = parse_bool_sv(val);
                } else if (key == "three_state") {
                    pin.has_three_state = true;
                } else if (key == "function") {
                    pin.function_str = std::move(val);
                    pin.function = LibertyLibrary::parse_function(pin.function_str);
                }
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "timing") {
                    (void)read_paren_args();
                    if (consume_char('{')) {
                        pin.timing_arcs.push_back(parse_timing(lib));
                    }
                } else if (key == "internal_power") {
                    (void)read_paren_args();
                    if (consume_char('{')) {
                        PowerArc pa = parse_internal_power(lib);
                        if (!pa.rise_power.empty() || !pa.fall_power.empty()) {
                            pin.internal_powers.push_back(std::move(pa));
                        }
                    }
                } else {
                    // Fast-skip receiver_capacitance, etc.
                    skip_paren_and_optional_block();
                }
            } else {
                ++pos_;
            }
        }
        return pin;
    }

    LibertyFfInfo parse_ff(const std::vector<std::string>& args) {
        LibertyFfInfo ff;
        if (args.size() >= 1) ff.iq_name = args[0];
        if (args.size() >= 2) ff.iqn_name = args[1];
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "clocked_on") {
                    parse_signal_polarity(val, ff.clocked_on, ff.clk_posedge);
                } else if (key == "next_state") {
                    ff.next_state = val;
                    ff.simple_next_state = is_simple_ident(val);
                    // Detect enable-DFFs such as EDFQ: next_state : "((E D) + (!E IQ))"
                    if (!ff.simple_next_state && !ff.iq_name.empty()) {
                        if (auto expr = LibertyLibrary::parse_function(val)) {
                            std::vector<std::string> vars;
                            auto collect_vars = [&](const BoolExpr& e, auto& self) -> void {
                                if (e.kind == BoolExpr::Kind::Var) {
                                    if (std::find(vars.begin(), vars.end(), e.var) == vars.end()) {
                                        vars.push_back(e.var);
                                    }
                                }
                                if (e.left) self(*e.left, self);
                                if (e.right) self(*e.right, self);
                            };
                            collect_vars(*expr, collect_vars);
                            if (vars.size() == 3 &&
                                std::find(vars.begin(), vars.end(), ff.iq_name) != vars.end()) {
                                std::vector<std::string> others;
                                for (const auto& v : vars) {
                                    if (v != ff.iq_name) others.push_back(v);
                                }
                                if (others.size() == 2) {
                                    for (int swap = 0; swap < 2; ++swap) {
                                        const std::string& e_cand = others[swap];
                                        const std::string& d_cand = others[1 - swap];
                                        uint16_t tt = expr->truth_table({e_cand, d_cand, ff.iq_name});
                                        if (tt == 0xD8D8u || tt == 0xE4E4u) {
                                            ff.has_enable         = true;
                                            ff.enable_pin         = e_cand;
                                            ff.enable_active_high = (tt == 0xD8D8u);
                                            ff.next_state         = d_cand;
                                            ff.simple_next_state  = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else if (key == "clear") {
                    ff.has_clear = true;
                    parse_signal_polarity(val, ff.clear, ff.clear_active_high);
                } else if (key == "preset") {
                    ff.has_preset = true;
                    parse_signal_polarity(val, ff.preset, ff.preset_active_high);
                }
            } else if (pos_ < n_ && src_[pos_] == '(') {
                skip_paren_and_optional_block();
            } else {
                ++pos_;
            }
        }
        return ff;
    }

    LibertyLatchInfo parse_latch(const std::vector<std::string>& args) {
        LibertyLatchInfo lat;
        if (args.size() >= 1) lat.iq_name = args[0];
        if (args.size() >= 2) lat.iqn_name = args[1];
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "enable") {
                    parse_signal_polarity(val, lat.enable_pin, lat.enable_active_high);
                } else if (key == "data_in") {
                    lat.data_pin = val;
                } else if (key == "clear") {
                    lat.has_clear = true;
                    parse_signal_polarity(val, lat.clear_pin, lat.clear_active_high);
                } else if (key == "preset") {
                    lat.has_preset = true;
                    parse_signal_polarity(val, lat.preset_pin, lat.preset_active_high);
                }
            } else if (pos_ < n_ && src_[pos_] == '(') {
                skip_paren_and_optional_block();
            } else {
                ++pos_;
            }
        }
        return lat;
    }

    LibertyPin parse_bus(const std::string& bus_name, const LibertyLibrary& lib) {
        LibertyPin pin;
        pin.name = bus_name;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "direction") {
                    if (val == "input") pin.direction = PinDir::Input;
                    else if (val == "output") pin.direction = PinDir::Output;
                    else if (val == "inout") pin.direction = PinDir::InOut;
                    else pin.direction = PinDir::Internal;
                } else if (key == "capacitance") {
                    pin.capacitance = fast_strtod(val, 0.0) * lib.cap_scale_to_pf;
                } else if (key == "clock") {
                    pin.is_clock = parse_bool_sv(val);
                }
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "pin") {
                    auto pargs = read_paren_args();
                    if (consume_char('{')) {
                        LibertyPin sub = parse_pin(pargs.empty() ? bus_name : pargs[0], lib);
                        if (sub.direction != PinDir::Input || pin.direction == PinDir::Input) {
                            pin.direction = sub.direction;
                        }
                        if (sub.capacitance > 0.0) pin.capacitance = sub.capacitance;
                        if (sub.is_clock) pin.is_clock = true;
                        for (auto& arc : sub.timing_arcs) pin.timing_arcs.push_back(std::move(arc));
                    }
                } else if (key == "timing") {
                    (void)read_paren_args();
                    if (consume_char('{')) {
                        pin.timing_arcs.push_back(parse_timing(lib));
                    }
                } else {
                    skip_paren_and_optional_block();
                }
            } else {
                ++pos_;
            }
        }
        return pin;
    }

    void parse_cell(LibertyCell& cell, const LibertyLibrary& lib) {
        bool has_disallowed_construct = false;
        bool has_statetable = false;
        bool has_cell_leakage = false;
        double leak_sum = 0.0;
        uint32_t leak_cnt = 0;
        std::string icg_style;
        while (pos_ < n_) {
            skip_ws_comments();
            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
            if (src_[pos_] == ';') { ++pos_; continue; }
            std::string_view key = read_ident();
            skip_ws_comments();
            if (pos_ < n_ && src_[pos_] == ':') {
                ++pos_;
                std::string val = read_simple_value();
                if (key == "area") cell.area = fast_strtod(val, 1.0);
                else if (key == "cell_leakage_power") {
                    cell.leakage_power_w = std::max(0.0, fast_strtod(val, 0.0)) * lib.leakage_scale_to_w;
                    has_cell_leakage = true;
                }
                else if (key == "dont_use") cell.dont_use = cell.dont_use || parse_bool_sv(val);
                else if (key == "dont_touch") cell.dont_touch = cell.dont_touch || parse_bool_sv(val);
                else if (key == "is_macro_cell") {
                    if (parse_bool_sv(val)) {
                        cell.is_macro = true;
                        has_disallowed_construct = true;
                    }
                } else if (key == "clock_gating_integrated_cell") {
                    cell.is_clock_gate = true;
                    icg_style = val;
                } else if (key == "pad_cell" || key == "is_filler_cell" || key == "is_tap_cell" ||
                           key == "is_decap_cell") {
                    if (parse_bool_sv(val)) {
                        has_disallowed_construct = true;
                    }
                }
            } else if (pos_ < n_ && src_[pos_] == '(') {
                if (key == "pin") {
                    auto pargs = read_paren_args();
                    if (consume_char('{')) {
                        auto pin = parse_pin(pargs.empty() ? std::string{} : pargs[0], lib);
                        if (pin.has_three_state) has_disallowed_construct = true;
                        cell.pins.push_back(std::move(pin));
                    }
                } else if (key == "bus") {
                    auto bargs = read_paren_args();
                    if (consume_char('{')) {
                        cell.pins.push_back(parse_bus(bargs.empty() ? std::string{} : bargs[0], lib));
                    }
                } else if (key == "ff") {
                    auto fargs = read_paren_args();
                    if (consume_char('{')) {
                        cell.is_sequential = true;
                        cell.ff = parse_ff(fargs);
                    }
                } else if (key == "latch") {
                    auto largs = read_paren_args();
                    if (consume_char('{')) {
                        cell.is_sequential = true;
                        cell.is_latch = true;
                        cell.latch = parse_latch(largs);
                    }
                } else if (key == "statetable" || key == "ff_bank" ||
                           key == "latch_bank" || key == "test_cell") {
                    if (key == "statetable") {
                        has_statetable = true;
                    } else if (key == "ff_bank" || key == "latch_bank") {
                        has_disallowed_construct = true;
                    }
                    skip_paren_and_optional_block();
                } else if (key == "leakage_power") {
                    (void)read_paren_args();
                    if (consume_char('{')) {
                        while (pos_ < n_) {
                            skip_ws_comments();
                            if (pos_ >= n_ || src_[pos_] == '}') { if (pos_ < n_) ++pos_; break; }
                            if (src_[pos_] == ';') { ++pos_; continue; }
                            std::string_view lkey = read_ident();
                            skip_ws_comments();
                            if (pos_ < n_ && src_[pos_] == ':') {
                                ++pos_;
                                std::string lval = read_simple_value();
                                if (lkey == "value") {
                                    leak_sum += std::max(0.0, fast_strtod(lval, 0.0));
                                    ++leak_cnt;
                                }
                            } else if (pos_ < n_ && src_[pos_] == '(') {
                                skip_paren_and_optional_block();
                            } else {
                                ++pos_;
                            }
                        }
                    }
                } else {
                    // Fast-skip pg_pin, memory, etc.
                    skip_paren_and_optional_block();
                }
            } else {
                ++pos_;
            }
        }
        if (!has_cell_leakage && leak_cnt > 0) {
            cell.leakage_power_w = (leak_sum / static_cast<double>(leak_cnt)) * lib.leakage_scale_to_w;
        }
        if (cell.is_clock_gate) {
            LibertyIcgInfo info;
            info.style   = std::move(icg_style);
            info.posedge = (info.style.find("negedge") == std::string::npos);
            for (const auto& p : cell.pins) {
                if (p.is_cg_clock) info.clk_pin = p.name;
                if (p.is_cg_enable) info.enable_pin = p.name;
                if (p.is_cg_test) info.test_pin = p.name;
                if (p.is_cg_out) info.out_pin = p.name;
            }
            if (!info.clk_pin.empty() && !info.enable_pin.empty() && !info.out_pin.empty()) {
                cell.icg = std::move(info);
            } else {
                cell.is_clock_gate = false;
                has_disallowed_construct = true;
            }
        }
        if (has_statetable && !cell.is_clock_gate) has_disallowed_construct = true;
        if (has_disallowed_construct) cell.dont_use = true;
    }

    std::string_view src_;
    size_t n_   = 0;
    size_t pos_ = 0;
    std::unordered_map<std::string, TemplateInfo> templates_;
};

} // namespace

// ============================================================================
// LibertyCell & LibertyLibrary Methods
// ============================================================================

std::vector<const LibertyPin*> LibertyCell::input_pins() const {
    std::vector<const LibertyPin*> out;
    for (const auto& p : pins) {
        if (p.direction == PinDir::Input) out.push_back(&p);
    }
    return out;
}

std::vector<const LibertyPin*> LibertyCell::output_pins() const {
    std::vector<const LibertyPin*> out;
    for (const auto& p : pins) {
        if (p.direction == PinDir::Output) out.push_back(&p);
    }
    return out;
}

const LibertyPin* LibertyCell::find_pin(const std::string& pin_name) const {
    for (const auto& p : pins) {
        if (p.name == pin_name) return &p;
    }
    return nullptr;
}

const LibertyPin* LibertyCell::primary_output() const {
    // For sequential cells with both Q and QN, prefer the non-inverted IQ output!
    if (is_sequential && ff.has_value() && !ff->iq_name.empty()) {
        for (const auto& p : pins) {
            if (p.direction == PinDir::Output && p.function_str == ff->iq_name) {
                return &p;
            }
        }
    }
    for (const auto& p : pins) {
        if (p.direction == PinDir::Output) return &p;
    }
    return nullptr;
}

std::vector<std::string> LibertyCell::comb_input_names() const {
    std::vector<std::string> names;
    for (const auto& p : pins) {
        if (p.direction == PinDir::Input && !p.is_clock) {
            names.push_back(p.name);
        }
    }
    return names;
}

std::optional<uint16_t> LibertyCell::comb_truth_table() const {
    if (is_sequential || is_clock_gate || dont_use) return std::nullopt;
    auto outs = output_pins();
    if (outs.size() != 1 || !outs[0]->function.has_value()) return std::nullopt;
    auto ins = comb_input_names();
    if (ins.size() > 4) return std::nullopt;
    return outs[0]->function->truth_table(ins);
}

std::optional<uint32_t> LibertyCell::comb_truth_table_5() const {
    if (is_sequential || is_clock_gate || dont_use) return std::nullopt;
    auto outs = output_pins();
    if (outs.size() != 1 || !outs[0]->function.has_value()) return std::nullopt;
    auto ins = comb_input_names();
    if (ins.size() > 5) return std::nullopt;
    return outs[0]->function->truth_table_5(ins);
}

double LibertyCell::max_arc_delay(const std::string& from_pin,
                                  const std::string& to_pin,
                                  double load_cap_pf,
                                  double input_slew_ns) const {
    const LibertyPin* outp = find_pin(to_pin);
    if (!outp) return 0.0;
    double best = 0.0;
    bool found = false;
    for (const auto& arc : outp->timing_arcs) {
        if (arc.related_pin == from_pin) {
            best = std::max(best, arc.max_delay(load_cap_pf, input_slew_ns));
            found = true;
        }
    }
    if (found) return best;
    return typical_delay(load_cap_pf);
}

double LibertyCell::max_arc_slew(const std::string& from_pin,
                                 const std::string& to_pin,
                                 double load_cap_pf,
                                 double input_slew_ns) const {
    const LibertyPin* outp = find_pin(to_pin);
    if (!outp) return input_slew_ns;
    double best = 0.0;
    bool found = false;
    for (const auto& arc : outp->timing_arcs) {
        if (arc.related_pin == from_pin) {
            best = std::max(best, arc.max_transition(load_cap_pf, input_slew_ns));
            found = true;
        }
    }
    return found ? best : std::max(0.015, input_slew_ns);
}

double LibertyCell::typical_delay(double load_cap_pf) const {
    const LibertyPin* outp = primary_output();
    if (!outp) return 0.05;
    double worst = 0.0;
    for (const auto& arc : outp->timing_arcs) {
        worst = std::max(worst, arc.max_delay(load_cap_pf));
    }
    return worst > 0.0 ? worst : 0.05;
}

double LibertyCell::clk_to_q_delay_rf(int out_rf, double load_cap_pf, double clk_slew_ns) const {
    const LibertyPin* outp = primary_output();
    if (!outp) return 0.08;
    double worst = 0.0;
    for (const auto& arc : outp->timing_arcs) {
        if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge" ||
            arc.timing_type.empty()) {
            worst = std::max(worst, arc.delay(out_rf, load_cap_pf, clk_slew_ns));
        }
    }
    return worst > 0.0 ? worst : 0.08;
}

double LibertyCell::clk_to_q_slew_rf(int out_rf, double load_cap_pf, double clk_slew_ns) const {
    const LibertyPin* outp = primary_output();
    if (!outp) return clk_slew_ns;
    double worst = 0.0;
    for (const auto& arc : outp->timing_arcs) {
        if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge" ||
            arc.timing_type.empty()) {
            worst = std::max(worst, arc.transition(out_rf, load_cap_pf, clk_slew_ns));
        }
    }
    return worst > 0.0 ? worst : 0.025;
}

double LibertyCell::clk_to_q_delay(double load_cap_pf, double clk_slew_ns) const {
    return std::max(clk_to_q_delay_rf(0, load_cap_pf, clk_slew_ns),
                    clk_to_q_delay_rf(1, load_cap_pf, clk_slew_ns));
}

double LibertyCell::clk_to_q_slew(double load_cap_pf, double clk_slew_ns) const {
    return std::max(clk_to_q_slew_rf(0, load_cap_pf, clk_slew_ns),
                    clk_to_q_slew_rf(1, load_cap_pf, clk_slew_ns));
}

double LibertyCell::d_to_q_delay_rf(int out_rf, double load_cap_pf, double data_slew_ns) const {
    const LibertyPin* outp = primary_output();
    if (!outp) return 0.06;
    const std::string dpin = latch.has_value() ? latch->data_pin : std::string("D");
    double worst = -1.0;
    for (const auto& arc : outp->timing_arcs) {
        if (arc.related_pin == dpin &&
            arc.timing_type != "rising_edge" && arc.timing_type != "falling_edge") {
            worst = std::max(worst, arc.delay(out_rf, load_cap_pf, data_slew_ns));
        }
    }
    return worst >= 0.0 ? worst : clk_to_q_delay_rf(out_rf, load_cap_pf, data_slew_ns);
}

double LibertyCell::d_to_q_slew_rf(int out_rf, double load_cap_pf, double data_slew_ns) const {
    const LibertyPin* outp = primary_output();
    if (!outp) return 0.03;
    const std::string dpin = latch.has_value() ? latch->data_pin : std::string("D");
    double worst = -1.0;
    for (const auto& arc : outp->timing_arcs) {
        if (arc.related_pin == dpin &&
            arc.timing_type != "rising_edge" && arc.timing_type != "falling_edge") {
            worst = std::max(worst, arc.transition(out_rf, load_cap_pf, data_slew_ns));
        }
    }
    return worst >= 0.0 ? worst : clk_to_q_slew_rf(out_rf, load_cap_pf, data_slew_ns);
}

double LibertyCell::setup_time_rf(const std::string& pin_name,
                                  int data_rf,
                                  double data_slew_ns,
                                  double clk_slew_ns) const {
    auto query_pin = [&](const LibertyPin& p) -> std::optional<double> {
        double worst = -1.0;
        for (const auto& arc : p.timing_arcs) {
            if (arc.timing_type.find("setup") != std::string::npos) {
                // constraint_template: axis1 = related_pin_transition (clk), axis2 = constrained_pin_transition (data)
                worst = std::max(worst, arc.delay(data_rf, data_slew_ns, clk_slew_ns));
            }
        }
        return worst >= 0.0 ? std::optional<double>(worst) : std::nullopt;
    };

    if (!pin_name.empty()) {
        if (const LibertyPin* p = find_pin(pin_name)) {
            if (auto v = query_pin(*p)) return *v;
        }
    }
    for (const auto& p : pins) {
        if (p.direction != PinDir::Input) continue;
        if (auto v = query_pin(p)) return *v;
    }
    return 0.04;
}

double LibertyCell::setup_time(double data_slew_ns, double clk_slew_ns) const {
    return std::max(setup_time_rf({}, 0, data_slew_ns, clk_slew_ns),
                    setup_time_rf({}, 1, data_slew_ns, clk_slew_ns));
}

double LibertyCell::hold_time_rf(const std::string& pin_name,
                                 int data_rf,
                                 double data_slew_ns,
                                 double clk_slew_ns) const {
    auto query_pin = [&](const LibertyPin& p) -> std::optional<double> {
        bool found = false;
        double worst = -1e9;
        for (const auto& arc : p.timing_arcs) {
            if (arc.timing_type.find("hold") != std::string::npos) {
                const NldmTable& tbl = (data_rf == 0) ? arc.cell_rise : arc.cell_fall;
                double v = !tbl.empty()
                               ? tbl.lookup(clk_slew_ns, data_slew_ns)
                               : (data_rf == 0 ? arc.intrinsic_rise : arc.intrinsic_fall);
                if (!found || v > worst) {
                    worst = v;
                    found = true;
                }
            }
        }
        return found ? std::optional<double>(worst) : std::nullopt;
    };

    if (!pin_name.empty()) {
        if (const LibertyPin* p = find_pin(pin_name)) {
            if (auto v = query_pin(*p)) return *v;
        }
    }
    for (const auto& p : pins) {
        if (p.direction != PinDir::Input) continue;
        if (auto v = query_pin(p)) return *v;
    }
    return 0.0;
}

double LibertyCell::internal_energy_j(const std::string& out_pin,
                                      double load_cap_pf,
                                      double input_slew_ns,
                                      double energy_scale_to_j) const {
    auto avg_pin_energy = [&](const LibertyPin& p) -> double {
        if (p.internal_powers.empty()) return 0.0;
        double sum = 0.0;
        for (const auto& pa : p.internal_powers) {
            sum += pa.avg_energy(load_cap_pf, input_slew_ns);
        }
        return (sum / static_cast<double>(p.internal_powers.size())) * energy_scale_to_j;
    };
    if (!out_pin.empty()) {
        if (const LibertyPin* p = find_pin(out_pin)) {
            double e = avg_pin_energy(*p);
            if (e > 0.0) return e;
        }
    }
    if (const LibertyPin* po = primary_output()) {
        double e = avg_pin_energy(*po);
        if (e > 0.0) return e;
    }
    // Include sequential/clock-pin hidden internal power if output pin table is absent.
    double total = 0.0;
    for (const auto& p : pins) {
        if (p.is_clock || p.direction == PinDir::Output) {
            total += avg_pin_energy(p);
        }
    }
    return total;
}

const LibertyCell* LibertyLibrary::find_cell(const std::string& cell_name) const {
    for (const auto& c : cells) {
        if (c.name == cell_name) return &c;
    }
    return nullptr;
}

namespace {

bool glob_match(std::string_view pat, std::string_view str) {
    size_t p = 0, s = 0, star = std::string_view::npos, match = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star  = p++;
            match = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++match;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

} // namespace

uint32_t LibertyLibrary::apply_dont_use(const std::string& glob_pattern) {
    uint32_t marked = 0;
    for (auto& c : cells) {
        if (!c.dont_use && glob_match(glob_pattern, c.name)) {
            c.dont_use = true;
            ++marked;
        }
    }
    return marked;
}

double WireLoadModel::estimate_length(uint32_t fanout) const {
    if (fanout == 0) return 0.0;
    if (fanout_length.empty()) {
        return slope > 0.0 ? slope * static_cast<double>(fanout) : 0.0;
    }
    if (fanout <= fanout_length.front().first) {
        return fanout_length.front().second;
    }
    if (fanout >= fanout_length.back().first) {
        const auto& last = fanout_length.back();
        return last.second + slope * static_cast<double>(fanout - last.first);
    }
    for (size_t i = 0; i + 1 < fanout_length.size(); ++i) {
        const auto& lo = fanout_length[i];
        const auto& hi = fanout_length[i + 1];
        if (fanout == lo.first) return lo.second;
        if (fanout == hi.first) return hi.second;
        if (fanout > lo.first && fanout < hi.first) {
            double t = static_cast<double>(fanout - lo.first) /
                       static_cast<double>(hi.first - lo.first);
            return lo.second + t * (hi.second - lo.second);
        }
    }
    return fanout_length.back().second;
}

const WireLoadModel* LibertyLibrary::find_wire_load(const std::string& wlm_name) const {
    for (const auto& w : wire_loads) {
        if (w.name == wlm_name) return &w;
    }
    return nullptr;
}

const WireLoadModel* LibertyLibrary::select_wire_load(double design_area,
                                                      const std::string& selection_name) const {
    const std::string sel_name =
        !selection_name.empty() ? selection_name : default_wire_load_selection;
    if (!sel_name.empty()) {
        for (const auto& wls : wire_load_selections) {
            if (wls.name != sel_name) continue;
            const WireLoadSelection::Entry* best = nullptr;
            for (const auto& e : wls.entries) {
                if (design_area >= e.min_area && design_area <= e.max_area) {
                    if (const auto* w = find_wire_load(e.wire_load_name)) return w;
                }
                if (!best || e.max_area > best->max_area) best = &e;
            }
            if (best) {
                if (const auto* w = find_wire_load(best->wire_load_name)) return w;
            }
        }
    }
    if (!default_wire_load.empty()) {
        if (const auto* w = find_wire_load(default_wire_load)) return w;
    }
    return wire_loads.empty() ? nullptr : &wire_loads.front();
}

uint32_t LibertyLibrary::merge_from(LibertyLibrary&& other) {
    std::unordered_set<std::string> existing;
    existing.reserve(cells.size());
    for (const auto& c : cells) existing.insert(c.name);
    uint32_t added = 0;
    for (auto& c : other.cells) {
        if (existing.insert(c.name).second) {
            cells.push_back(std::move(c));
            ++added;
        }
    }
    for (auto& w : other.wire_loads) {
        if (!find_wire_load(w.name)) wire_loads.push_back(std::move(w));
    }
    for (auto& s : other.wire_load_selections) {
        bool dup = false;
        for (const auto& cur : wire_load_selections) {
            if (cur.name == s.name) { dup = true; break; }
        }
        if (!dup) wire_load_selections.push_back(std::move(s));
    }
    if (default_wire_load.empty()) default_wire_load = other.default_wire_load;
    if (default_wire_load_mode.empty()) default_wire_load_mode = other.default_wire_load_mode;
    if (default_wire_load_selection.empty()) {
        default_wire_load_selection = other.default_wire_load_selection;
    }
    return added;
}

std::optional<FaCellInfo> LibertyLibrary::find_full_adder() const {
    std::optional<FaCellInfo> best;
    for (const auto& c : cells) {
        if (c.dont_use || c.is_sequential) continue;
        auto outs = c.output_pins();
        if (outs.size() != 2) continue;
        if (!outs[0]->function.has_value() || !outs[1]->function.has_value()) continue;
        auto ins = c.comb_input_names();
        if (ins.size() != 3) continue;

        const uint16_t tt0 = outs[0]->function->truth_table(ins);
        const uint16_t tt1 = outs[1]->function->truth_table(ins);

        auto is_xor3 = [](uint16_t tt, bool& inv) {
            if (tt == 0x9696u) { inv = false; return true; }
            if (tt == 0x6969u) { inv = true;  return true; }
            return false;
        };
        auto is_maj3 = [](uint16_t tt, bool& inv) {
            if (tt == 0xE8E8u) { inv = false; return true; }
            if (tt == 0x1717u) { inv = true;  return true; }
            return false;
        };

        FaCellInfo info;
        info.cell = &c;
        info.in_pins = {ins[0], ins[1], ins[2]};
        bool matched = false;
        if (is_xor3(tt0, info.sum_inverted) && is_maj3(tt1, info.cout_inverted)) {
            info.sum_pin  = outs[0]->name;
            info.cout_pin = outs[1]->name;
            matched = true;
        } else if (is_xor3(tt1, info.sum_inverted) && is_maj3(tt0, info.cout_inverted)) {
            info.sum_pin  = outs[1]->name;
            info.cout_pin = outs[0]->name;
            matched = true;
        }
        if (matched) {
            bool better = !best.has_value() || (c.area + 1e-6 < best->cell->area);
            if (!better && std::abs(c.area - best->cell->area) <= 1e-6) {
                better = (c.typical_delay(0.005) < best->cell->typical_delay(0.005));
            }
            if (better) best = std::move(info);
        }
    }
    return best;
}

std::optional<HaCellInfo> LibertyLibrary::find_half_adder() const {
    std::optional<HaCellInfo> best;
    for (const auto& c : cells) {
        if (c.dont_use || c.is_sequential) continue;
        auto outs = c.output_pins();
        if (outs.size() != 2) continue;
        if (!outs[0]->function.has_value() || !outs[1]->function.has_value()) continue;
        auto ins = c.comb_input_names();
        if (ins.size() != 2) continue;

        const uint16_t tt0 = outs[0]->function->truth_table(ins);
        const uint16_t tt1 = outs[1]->function->truth_table(ins);

        auto is_xor2 = [](uint16_t tt, bool& inv) {
            if (tt == 0x6666u) { inv = false; return true; }
            if (tt == 0x9999u) { inv = true;  return true; }
            return false;
        };
        auto is_and2 = [](uint16_t tt, bool& inv) {
            if (tt == 0x8888u) { inv = false; return true; }
            if (tt == 0x7777u) { inv = true;  return true; }
            return false;
        };

        HaCellInfo info;
        info.cell = &c;
        info.in_pins = {ins[0], ins[1]};
        bool matched = false;
        if (is_xor2(tt0, info.sum_inverted) && is_and2(tt1, info.cout_inverted)) {
            info.sum_pin  = outs[0]->name;
            info.cout_pin = outs[1]->name;
            matched = true;
        } else if (is_xor2(tt1, info.sum_inverted) && is_and2(tt0, info.cout_inverted)) {
            info.sum_pin  = outs[1]->name;
            info.cout_pin = outs[0]->name;
            matched = true;
        }
        if (matched) {
            bool better = !best.has_value() || (c.area + 1e-6 < best->cell->area);
            if (!better && std::abs(c.area - best->cell->area) <= 1e-6) {
                better = (c.typical_delay(0.005) < best->cell->typical_delay(0.005));
            }
            if (better) best = std::move(info);
        }
    }
    return best;
}

const LibertyCell* LibertyLibrary::find_clock_gate(bool posedge,
                                                   uint32_t fanout_hint,
                                                   bool allow_dont_use_fallback) const {
    auto collect = [&](bool ignore_dont_use) {
        std::vector<const LibertyCell*> out;
        for (const auto& c : cells) {
            if ((!ignore_dont_use && c.dont_use) || !c.is_clock_gate || !c.icg.has_value()) continue;
            if (c.icg->posedge != posedge) continue;
            if (c.icg->clk_pin.empty() || c.icg->enable_pin.empty() || c.icg->out_pin.empty()) continue;
            out.push_back(&c);
        }
        return out;
    };
    std::vector<const LibertyCell*> cands = collect(false);
    if (cands.empty() && allow_dont_use_fallback) {
        cands = collect(true);
    }
    if (cands.empty()) return nullptr;
    std::sort(cands.begin(), cands.end(), [](const LibertyCell* a, const LibertyCell* b) {
        if (std::abs(a->area - b->area) > 1e-6) return a->area < b->area;
        return a->name < b->name;
    });
    const double min_area = cands.front()->area;
    // Scale target ICG area multiplier with fanout bank size so 48..96-flop banks pick
    // medium/high-drive ICGs (e.g. D4/D6) while small 4..16-flop banks stay compact (D1/D2).
    double target_mult = 1.0;
    if (fanout_hint >= 48) target_mult = 2.20;
    else if (fanout_hint >= 24) target_mult = 1.65;
    else if (fanout_hint >= 12) target_mult = 1.25;
    else if (fanout_hint > 8) target_mult = 1.10;

    const LibertyCell* chosen = cands.front();
    for (const auto* c : cands) {
        if (c->area <= min_area * target_mult + 1e-4) {
            chosen = c;
        } else {
            break;
        }
    }
    return chosen;
}

std::vector<const LibertyCell*> LibertyLibrary::equivalent_cells(const LibertyCell& cell) const {
    std::vector<const LibertyCell*> eq;
    if (cell.is_clock_gate) return eq;
    const auto* out0 = cell.primary_output();
    if (!out0) return eq;

    if (cell.is_sequential) {
        auto outs0 = cell.output_pins();
        if (cell.is_latch && cell.latch.has_value()) {
            for (const auto& cand : cells) {
                if (cand.dont_use || !cand.is_latch || !cand.latch.has_value()) continue;
                auto cand_outs = cand.output_pins();
                if (cand_outs.size() != outs0.size()) continue;
                bool same_outs = true;
                for (const auto* op : outs0) {
                    if (!cand.find_pin(op->name)) { same_outs = false; break; }
                }
                if (!same_outs) continue;
                if (cand.latch->enable_active_high == cell.latch->enable_active_high &&
                    cand.latch->has_clear == cell.latch->has_clear &&
                    cand.latch->clear_active_high == cell.latch->clear_active_high &&
                    cand.latch->has_preset == cell.latch->has_preset &&
                    cand.latch->preset_active_high == cell.latch->preset_active_high &&
                    cand.latch->enable_pin == cell.latch->enable_pin &&
                    cand.latch->data_pin == cell.latch->data_pin &&
                    cand.primary_output() && cand.primary_output()->name == out0->name) {
                    eq.push_back(&cand);
                }
            }
            std::sort(eq.begin(), eq.end(), [](const LibertyCell* a, const LibertyCell* b) {
                return a->area < b->area;
            });
            return eq;
        }
        for (const auto& cand : cells) {
            if (cand.dont_use || !cand.is_sequential) continue;
            if (!cand.ff.has_value() || !cell.ff.has_value()) continue;
            if (cand.ff->simple_next_state != cell.ff->simple_next_state) continue;
            // Require identical output pin names (e.g. {Q, QN} vs {Q}) so sizing never swaps
            // a DFF driving QN to a Q-only variant that lacks the QN port.
            auto cand_outs = cand.output_pins();
            if (cand_outs.size() != outs0.size()) continue;
            bool same_outs = true;
            for (const auto* op : outs0) {
                if (!cand.find_pin(op->name)) { same_outs = false; break; }
            }
            if (!same_outs) continue;
            if (cand.ff->clk_posedge == cell.ff->clk_posedge &&
                cand.ff->has_clear == cell.ff->has_clear &&
                cand.ff->clear_active_high == cell.ff->clear_active_high &&
                cand.ff->has_preset == cell.ff->has_preset &&
                cand.ff->preset_active_high == cell.ff->preset_active_high &&
                cand.ff->has_enable == cell.ff->has_enable &&
                cand.ff->enable_pin == cell.ff->enable_pin &&
                cand.ff->enable_active_high == cell.ff->enable_active_high &&
                cand.ff->clocked_on == cell.ff->clocked_on &&
                cand.ff->next_state == cell.ff->next_state &&
                cand.comb_input_names() == cell.comb_input_names() &&
                cand.primary_output() && cand.primary_output()->name == out0->name) {
                eq.push_back(&cand);
            }
        }
    } else {
        auto ins0  = cell.comb_input_names();
        auto outs0 = cell.output_pins();
        if (outs0.empty() || ins0.size() > 6) return eq;

        // Support 1-output & multi-output families up to 6 inputs (e.g. MUX4, AOI222, OAI222, FA1, HA1)!
        auto compute_tt64 = [](const BoolExpr& fn, const std::vector<std::string>& ins) -> uint64_t {
            if (ins.size() <= 5) return static_cast<uint64_t>(fn.truth_table_5(ins));
            uint64_t tt = 0;
            for (uint32_t m = 0; m < 64u; ++m) {
                std::map<std::string, bool> env;
                for (size_t i = 0; i < ins.size(); ++i) env[ins[i]] = ((m >> i) & 1u) != 0u;
                if (fn.eval(env)) tt |= (1ULL << m);
            }
            return tt;
        };

        std::map<std::string, uint64_t> sig0;
        for (const auto* op : outs0) {
            if (!op->function.has_value()) return eq;
            sig0[op->name] = compute_tt64(*op->function, ins0);
        }

        for (const auto& cand : cells) {
            if (cand.dont_use || cand.is_sequential || cand.is_clock_gate) continue;
            auto insc  = cand.comb_input_names();
            auto outsc = cand.output_pins();
            if (insc != ins0 || outsc.size() != outs0.size()) continue;
            bool match = true;
            for (const auto* op : outsc) {
                auto it = sig0.find(op->name);
                if (it == sig0.end() || !op->function.has_value() ||
                    compute_tt64(*op->function, insc) != it->second) {
                    match = false;
                    break;
                }
            }
            if (match) eq.push_back(&cand);
        }
    }

    // Sort by ascending area, and for equal area (multi-Vt: HVT/RVT/LVT) by descending delay
    // so stepping forward upgrades HVT -> RVT -> LVT at zero area cost, then higher drives!
    std::sort(eq.begin(), eq.end(), [](const LibertyCell* a, const LibertyCell* b) {
        if (std::abs(a->area - b->area) > 1e-6) return a->area < b->area;
        return a->typical_delay(0.005) > b->typical_delay(0.005);
    });
    return eq;
}

std::optional<BoolExpr> LibertyLibrary::parse_function(const std::string& expr_str,
                                                       std::string* err) {
    FuncParser p(expr_str);
    auto ast = p.parse();
    if (!ast) {
        if (err) *err = "failed to parse Liberty function: '" + expr_str + "'";
        return std::nullopt;
    }
    return *ast;
}

std::optional<LibertyLibrary> LibertyLibrary::parse_string(const std::string& text,
                                                           std::string* err) {
    LibertyLibrary lib;
    StreamLibParser parser(text);
    if (!parser.parse(lib, err)) return std::nullopt;
    return lib;
}

std::optional<LibertyLibrary> LibertyLibrary::parse_file(const std::string& path,
                                                         std::string* err) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        if (err) *err = "cannot open Liberty file: " + path;
        return std::nullopt;
    }
    const auto sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(sz), '\0');
    if (sz > 0 && !ifs.read(buf.data(), sz)) {
        if (err) *err = "failed to read Liberty file: " + path;
        return std::nullopt;
    }
    return parse_string(buf, err);
}

} // namespace neo::tech
