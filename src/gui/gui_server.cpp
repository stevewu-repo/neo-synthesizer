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

#include "neo/gui/gui_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace neo::gui {

namespace {

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::string json_num(double v) {
    if (!std::isfinite(v)) return "0";
    std::ostringstream oss;
    oss << std::setprecision(6) << v;
    return oss.str();
}

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            char hex[3] = {s[i + 1], s[i + 2], '\0'};
            char* end = nullptr;
            long v = std::strtol(hex, &end, 16);
            if (end == hex + 2) {
                out.push_back(static_cast<char>(v));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::unordered_map<std::string, std::string> parse_query(const std::string& q) {
    std::unordered_map<std::string, std::string> params;
    size_t pos = 0;
    while (pos < q.size()) {
        size_t amp = q.find('&', pos);
        if (amp == std::string::npos) amp = q.size();
        std::string pair = q.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            params[url_decode(pair.substr(0, eq))] = url_decode(pair.substr(eq + 1));
        } else if (!pair.empty()) {
            params[url_decode(pair)] = "";
        }
        pos = amp + 1;
    }
    return params;
}

bool is_cell_output_port(const ir::Cell& c, const std::string& pname, const tech::LibertyLibrary* lib) {
    if ((c.kind == ir::CellKind::TargetCell || c.kind == ir::CellKind::Instance) && lib) {
        if (const auto* lc = lib->find_cell(c.type_name)) {
            if (const auto* pin = lc->find_pin(pname)) {
                return pin->direction == tech::PinDir::Output || pin->direction == tech::PinDir::InOut;
            }
        }
    }
    if (c.kind == ir::CellKind::GFa || c.kind == ir::CellKind::GHa) {
        return pname == "S" || pname == "CO";
    }
    return pname == "Y" || pname == "Q" || pname == "QN" || pname == "ZN" ||
           pname == "Z" || pname == "GCLK" || pname == "ECK" || pname == "SO" ||
           pname == "S" || pname == "CO" || pname == "rd_out" || pname == "dout" ||
           pname == "dout0" || pname == "dout1";
}

uint8_t classify_cell(const ir::Cell& c, const tech::LibertyLibrary* lib) {
    if (c.kind == ir::CellKind::Instance) {
        if (lib) {
            if (const auto* lc = lib->find_cell(c.type_name)) {
                if (lc->is_macro) return 2;
                if (lc->is_sequential || lc->is_clock_gate) return 1;
            }
        }
        return 2; // macro / submodule instance
    }
    if (c.kind == ir::CellKind::TargetCell && lib) {
        if (const auto* lc = lib->find_cell(c.type_name)) {
            if (lc->is_macro) return 2;
            if (lc->is_sequential || lc->is_clock_gate) return 1;
            return 0;
        }
    }
    if (ir::is_sequential_cell(c.kind)) {
        return 1; // seq
    }
    return 0; // comb
}

std::string hierarchy_prefix(const std::string& cell_name) {
    // Flattened Neo hierarchy names use "__" as separator (e.g. u_partition_a__u_cmac__...).
    size_t pos = cell_name.find("__");
    if (pos != std::string::npos && pos > 0) {
        // If top wrapper is a single outer prefix like "u_soc", descend one level for richer treemap.
        std::string p1 = cell_name.substr(0, pos);
        size_t pos2 = cell_name.find("__", pos + 2);
        if (pos2 != std::string::npos && (p1 == "u_soc" || p1 == "u_core" || p1 == "u_partition_c" ||
                                          p1 == "u_partition_a" || p1 == "u_partition_p" ||
                                          p1 == "u_partition_o" || p1 == "u_partition_m")) {
            return cell_name.substr(0, pos2);
        }
        return p1;
    }
    size_t slash = cell_name.find('/');
    if (slash != std::string::npos && slash > 0) {
        return cell_name.substr(0, slash);
    }
    if (cell_name.rfind("_abc_", 0) == 0 || cell_name.rfind("_cell_", 0) == 0 ||
        cell_name.rfind("_hfn_", 0) == 0) {
        return "(top_flat)";
    }
    return "(top)";
}

std::string cell_vt_class(const std::string& type_name) {
    if (type_name.find("SLVT") != std::string::npos || type_name.find("ULVT") != std::string::npos) return "ULVT";
    if (type_name.find("LVT") != std::string::npos) return "LVT";
    if (type_name.find("HVT") != std::string::npos) return "HVT";
    return "RVT";
}

void send_all(int fd, const void* data, size_t len) {
    const char* p = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void send_http_response(int fd, const char* status, const char* content_type,
                        const void* body, size_t body_len) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body_len << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n\r\n";
    std::string h = hdr.str();
    send_all(fd, h.data(), h.size());
    if (body_len > 0) send_all(fd, body, body_len);
}

void send_http_text(int fd, const char* status, const char* content_type, const std::string& body) {
    send_http_response(fd, status, content_type, body.data(), body.size());
}

/// Simple binary-space-partitioning treemap layout over sorted weighted groups.
void layout_treemap_rect(std::vector<std::pair<size_t, double>>& items,
                         size_t begin, size_t end,
                         float x, float y, float w, float h,
                         std::vector<std::array<float, 4>>& out_rects) {
    if (begin >= end) return;
    if (end - begin == 1) {
        out_rects[items[begin].first] = {x, y, w, h};
        return;
    }
    double total = 0.0;
    for (size_t i = begin; i < end; ++i) total += items[i].second;
    if (total <= 0.0) {
        double frac = 1.0 / static_cast<double>(end - begin);
        for (size_t i = begin; i < end; ++i) {
            out_rects[items[i].first] = {
                x + static_cast<float>((i - begin) * frac) * w, y,
                static_cast<float>(frac) * w, h
            };
        }
        return;
    }
    double acc = 0.0;
    size_t split = begin + 1;
    for (size_t i = begin; i < end - 1; ++i) {
        acc += items[i].second;
        split = i + 1;
        if (acc >= total * 0.5) break;
    }
    float ratio = static_cast<float>(acc / total);
    if (w >= h) {
        float w1 = w * ratio;
        layout_treemap_rect(items, begin, split, x, y, w1, h, out_rects);
        layout_treemap_rect(items, split, end, x + w1, y, w - w1, h, out_rects);
    } else {
        float h1 = h * ratio;
        layout_treemap_rect(items, begin, split, x, y, w, h1, out_rects);
        layout_treemap_rect(items, split, end, x, y + h1, w, h - h1, out_rects);
    }
}

} // namespace

GuiServer::GuiServer() = default;

GuiServer::~GuiServer() {
    stop();
}

std::string GuiServer::url() const {
    return "http://127.0.0.1:" + std::to_string(port_.load());
}

bool GuiServer::open_in_browser(const std::string& target_url) {
    // Only allow loopback URLs to be passed to shell launcher.
    if (target_url.rfind("http://127.0.0.1:", 0) != 0) return false;
#if defined(__APPLE__)
    std::string cmd = "open \"" + target_url + "\" >/dev/null 2>&1 &";
#else
    std::string cmd = "xdg-open \"" + target_url + "\" >/dev/null 2>&1 &";
#endif
    return std::system(cmd.c_str()) == 0;
}

bool GuiServer::start(GuiContext ctx, uint16_t requested_port, std::string* err_out) {
    stop();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ctx_ = ctx;
        overview_dirty_ = true;
        hier_dirty_     = true;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (err_out) *err_out = "failed to create loopback socket";
        return false;
    }
    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(requested_port);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        if (err_out) *err_out = "failed to bind 127.0.0.1:" + std::to_string(requested_port);
        return false;
    }
    if (::listen(fd, 32) < 0) {
        ::close(fd);
        if (err_out) *err_out = "failed to listen on loopback socket";
        return false;
    }

    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
        port_.store(ntohs(bound.sin_port));
    } else {
        port_.store(requested_port);
    }

    listen_fd_ = fd;
    running_.store(true);
    thread_ = std::thread([this]() { serve_loop(); });
    return true;
}

void GuiServer::update_context(GuiContext ctx) {
    std::lock_guard<std::mutex> lk(mu_);
    ctx_ = ctx;
    overview_dirty_ = true;
    hier_dirty_     = true;
}

void GuiServer::stop() {
    running_.store(false);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    port_.store(0);
}

void GuiServer::serve_loop() {
    while (running_.load()) {
        pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        // 100 ms poll timeout ensures stop_gui exits promptly without busy-waiting.
        int rc = ::poll(&pfd, 1, 100);
        if (rc <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        sockaddr_in cli{};
        socklen_t clen = sizeof(cli);
        int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clen);
        if (cfd < 0) continue;
        handle_client(cfd);
        ::close(cfd);
    }
}

void GuiServer::handle_client(int client_fd) {
    // 2s receive timeout prevents stalled connections from blocking the single listener.
    timeval tv{};
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char buf[4096];
    ssize_t n = ::recv(client_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return;
    buf[n] = '\0';

    std::istringstream req(buf);
    std::string method, target;
    req >> method >> target;
    if (method != "GET") {
        send_http_text(client_fd, "405 Method Not Allowed", "text/plain", "Only GET is supported\n");
        return;
    }

    std::string path = target;
    std::string query;
    size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }
    auto params = parse_query(query);

    if (path == "/" || path == "/index.html") {
        send_http_text(client_fd, "200 OK", "text/html; charset=utf-8", build_index_html());
    } else if (path == "/api/summary") {
        send_http_text(client_fd, "200 OK", "application/json", build_summary_json());
    } else if (path == "/api/paths") {
        uint32_t max_p = 30;
        if (params.count("max")) {
            int v = std::atoi(params["max"].c_str());
            if (v > 0 && v <= 200) max_p = static_cast<uint32_t>(v);
        }
        std::string grp = params.count("group") ? params["group"] : "";
        if (grp == "ALL") grp.clear();
        send_http_text(client_fd, "200 OK", "application/json", build_paths_json(max_p, grp));
    } else if (path == "/api/cone") {
        int path_idx = -1;
        if (params.count("path")) path_idx = std::atoi(params["path"].c_str());
        std::string cell_q = params.count("cell") ? params["cell"] : "";
        std::string grp = params.count("group") ? params["group"] : "";
        if (grp == "ALL") grp.clear();
        int depth = 2;
        if (params.count("depth")) depth = std::clamp(std::atoi(params["depth"].c_str()), 0, 5);
        std::vector<uint32_t> extra_cells;
        if (params.count("extra")) {
            std::stringstream ss(params["extra"]);
            std::string tok;
            while (std::getline(ss, tok, ',') && extra_cells.size() < 480) {
                if (!tok.empty()) {
                    long v = std::strtol(tok.c_str(), nullptr, 10);
                    if (v >= 0) extra_cells.push_back(static_cast<uint32_t>(v));
                }
            }
        }
        int expand_in  = params.count("expand_in")  ? std::atoi(params["expand_in"].c_str())  : -1;
        int expand_out = params.count("expand_out") ? std::atoi(params["expand_out"].c_str()) : -1;
        send_http_text(client_fd, "200 OK", "application/json",
                       build_cone_json(path_idx, cell_q, depth, grp, extra_cells, expand_in, expand_out));
    } else if (path == "/api/hierarchy") {
        std::string hpath = params.count("path") ? params["path"] : "";
        std::string hflt  = params.count("filter") ? params["filter"] : "";
        send_http_text(client_fd, "200 OK", "application/json", build_hierarchy_json(hpath, hflt));
    } else if (path == "/api/hier_view") {
        std::string hpath = params.count("path") ? params["path"] : "";
        std::string exp_t = params.count("expand_type") ? params["expand_type"] : "";
        std::string vmode = params.count("view") ? params["view"] : "auto";
        send_http_text(client_fd, "200 OK", "application/json",
                       build_hier_view_json(hpath, exp_t, vmode));
    } else if (path == "/api/overview_meta") {
        send_http_text(client_fd, "200 OK", "application/json", build_overview_meta_json());
    } else if (path == "/api/overview") {
        std::string mode = params.count("color") ? params["color"] : "slack";
        auto bin = build_overview_binary(mode);
        send_http_response(client_fd, "200 OK", "application/octet-stream", bin.data(), bin.size());
    } else if (path == "/api/pick") {
        float x = params.count("x") ? std::strtof(params["x"].c_str(), nullptr) : -1.0f;
        float y = params.count("y") ? std::strtof(params["y"].c_str(), nullptr) : -1.0f;
        send_http_text(client_fd, "200 OK", "application/json", build_pick_json(x, y));
    } else if (path == "/api/search") {
        std::string q = params.count("q") ? params["q"] : "";
        uint32_t lim = 40;
        if (params.count("limit")) {
            int v = std::atoi(params["limit"].c_str());
            if (v > 0 && v <= 200) lim = static_cast<uint32_t>(v);
        }
        send_http_text(client_fd, "200 OK", "application/json", build_search_json(q, lim));
    } else {
        send_http_text(client_fd, "404 Not Found", "text/plain", "Not Found\n");
    }
}

std::string GuiServer::build_index_html() {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
#ifdef NEO_GUI_HTML_PATH
    candidates.emplace_back(NEO_GUI_HTML_PATH);
#endif
    candidates.emplace_back("gui/index.html");
    candidates.emplace_back("../gui/index.html");
    for (const auto& p : candidates) {
        std::ifstream ifs(p);
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            return ss.str();
        }
    }
    return "<!doctype html><html><body><h2>Neo GUI HTML not found (expected gui/index.html)</h2></body></html>";
}

void GuiServer::rebuild_overview_locked() {
    if (!overview_dirty_) return;
    overview_dirty_ = false;
    overview_cells_.clear();
    overview_groups_.clear();
    if (!ctx_.top_module) return;

    const ir::Module& mod = *ctx_.top_module;
    const sta::StaReport* rep = ctx_.sta_report;

    // 1. Group cells by hierarchy prefix and compute slack range.
    std::unordered_map<std::string, uint16_t> grp_idx;
    std::vector<std::vector<uint32_t>> grp_members;
    double min_s = std::numeric_limits<double>::infinity();
    double max_s = -std::numeric_limits<double>::infinity();

    for (uint32_t ci = 0; ci < mod.cells.size(); ++ci) {
        const auto& c = mod.cells[ci];
        std::string gname = hierarchy_prefix(c.name);
        auto it = grp_idx.find(gname);
        uint16_t gid = 0;
        if (it == grp_idx.end()) {
            gid = static_cast<uint16_t>(overview_groups_.size());
            grp_idx[gname] = gid;
            overview_groups_.push_back(OverviewGroup{gname, 0, 0, 0, 0, 0, 0.0});
            grp_members.emplace_back();
        } else {
            gid = it->second;
        }
        grp_members[gid].push_back(ci);
        overview_groups_[gid].cell_count++;
        double area = 1.0;
        if ((c.kind == ir::CellKind::TargetCell || c.kind == ir::CellKind::Instance) && ctx_.library) {
            if (const auto* lc = ctx_.library->find_cell(c.type_name)) {
                area = std::max(0.25, lc->area);
            }
        } else if (c.kind == ir::CellKind::Instance) {
            area = 64.0;
        }
        overview_groups_[gid].area += area;
        if (rep && ci < rep->cell_slack.size() && std::isfinite(rep->cell_slack[ci]) &&
            std::abs(rep->cell_slack[ci]) < 1e6) {
            min_s = std::min(min_s, rep->cell_slack[ci]);
            max_s = std::max(max_s, rep->cell_slack[ci]);
        }
    }
    if (!std::isfinite(min_s)) { min_s = -0.1; max_s = 1.0; }
    if (max_s - min_s < 1e-4) max_s = min_s + 1.0;
    overview_min_slack_ = min_s;
    overview_max_slack_ = max_s;

    // Cap displayed hierarchy groups to top 48 by cell count (merging tiny tail into "(other)")
    // so the treemap stays crisp and legible on 286k-cell SoCs.
    constexpr size_t kMaxTreemapGroups = 48;
    if (overview_groups_.size() > kMaxTreemapGroups) {
        std::vector<size_t> order(overview_groups_.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return overview_groups_[a].cell_count > overview_groups_[b].cell_count;
        });
        std::vector<OverviewGroup> kept;
        std::vector<std::vector<uint32_t>> kept_m;
        kept.reserve(kMaxTreemapGroups);
        kept_m.reserve(kMaxTreemapGroups);
        for (size_t i = 0; i < kMaxTreemapGroups - 1; ++i) {
            kept.push_back(overview_groups_[order[i]]);
            kept_m.push_back(std::move(grp_members[order[i]]));
        }
        OverviewGroup other{"(other)", 0, 0, 0, 0, 0, 0.0};
        std::vector<uint32_t> other_m;
        for (size_t i = kMaxTreemapGroups - 1; i < order.size(); ++i) {
            other.cell_count += overview_groups_[order[i]].cell_count;
            other.area += overview_groups_[order[i]].area;
            auto& src = grp_members[order[i]];
            other_m.insert(other_m.end(), src.begin(), src.end());
        }
        kept.push_back(std::move(other));
        kept_m.push_back(std::move(other_m));
        overview_groups_ = std::move(kept);
        grp_members = std::move(kept_m);
    }

    // 2. Compute treemap bounding rectangles in normalized [0..1] x [0..1] canvas space.
    std::vector<std::pair<size_t, double>> weights;
    weights.reserve(overview_groups_.size());
    for (size_t i = 0; i < overview_groups_.size(); ++i) {
        weights.emplace_back(i, std::max(1.0, static_cast<double>(overview_groups_[i].cell_count)));
    }
    std::sort(weights.begin(), weights.end(), [](const auto& a, const auto& b) {
        return a.second > b.second;
    });
    std::vector<std::array<float, 4>> rects(overview_groups_.size());
    layout_treemap_rect(weights, 0, weights.size(), 0.01f, 0.01f, 0.98f, 0.98f, rects);

    overview_cells_.reserve(mod.cells.size());
    for (size_t g = 0; g < overview_groups_.size(); ++g) {
        const float pad = 0.003f;
        float gx = rects[g][0] + pad;
        float gy = rects[g][1] + pad;
        float gw = std::max(0.002f, rects[g][2] - 2.0f * pad);
        float gh = std::max(0.002f, rects[g][3] - 2.0f * pad);
        overview_groups_[g].x = gx;
        overview_groups_[g].y = gy;
        overview_groups_[g].w = gw;
        overview_groups_[g].h = gh;

        auto& members = grp_members[g];
        // Sort cells inside each module by slack (critical cells clustered in top-left of module).
        if (rep && !rep->cell_slack.empty()) {
            std::sort(members.begin(), members.end(), [&](uint32_t a, uint32_t b) {
                double sa = (a < rep->cell_slack.size()) ? rep->cell_slack[a] : 1e9;
                double sb = (b < rep->cell_slack.size()) ? rep->cell_slack[b] : 1e9;
                return sa < sb;
            });
        }
        const size_t n = members.size();
        if (n == 0) continue;
        const float aspect = std::max(0.1f, gw / gh);
        uint32_t cols = std::max(1u, static_cast<uint32_t>(std::ceil(std::sqrt(static_cast<double>(n) * aspect))));
        uint32_t rows = std::max(1u, static_cast<uint32_t>((n + cols - 1) / cols));
        const float cw = gw / static_cast<float>(cols);
        const float ch = gh / static_cast<float>(rows);
        const float cell_pad_x = cw * 0.10f;
        const float cell_pad_y = ch * 0.10f;

        for (size_t idx = 0; idx < n; ++idx) {
            uint32_t ci = members[idx];
            uint32_t r = static_cast<uint32_t>(idx / cols);
            uint32_t col = static_cast<uint32_t>(idx % cols);
            OverviewCell oc;
            oc.x = gx + static_cast<float>(col) * cw + cell_pad_x;
            oc.y = gy + static_cast<float>(r) * ch + cell_pad_y;
            oc.w = std::max(cw - 2.0f * cell_pad_x, cw * 0.5f);
            oc.h = std::max(ch - 2.0f * cell_pad_y, ch * 0.5f);
            oc.cell_id = ci;
            oc.category = classify_cell(mod.cells[ci], ctx_.library);
            oc.group_id = static_cast<uint16_t>(g);
            if (rep && ci < rep->cell_slack.size() && std::isfinite(rep->cell_slack[ci]) &&
                std::abs(rep->cell_slack[ci]) < 1e6) {
                double s = rep->cell_slack[ci];
                // Map negative slacks to [0..0.45], near-zero [0..0.15ns] to [0.45..0.70], positive to [0.70..1.0].
                if (s < 0.0) {
                    double denom = std::max(0.05, -min_s);
                    oc.slack_norm = static_cast<float>(std::clamp(0.45 * (1.0 + s / denom), 0.0, 0.45));
                } else {
                    double denom = std::max(0.15, max_s);
                    oc.slack_norm = static_cast<float>(std::clamp(0.45 + 0.55 * (s / denom), 0.45, 1.0));
                }
            } else {
                oc.slack_norm = 0.85f;
            }
            overview_cells_.push_back(oc);
        }
    }
}

std::string GuiServer::build_summary_json() {
    std::lock_guard<std::mutex> lk(mu_);
    rebuild_overview_locked();
    const ir::Module* mod = ctx_.top_module;
    const sta::StaReport* rep = ctx_.sta_report;

    std::ostringstream oss;
    oss << "{";
    oss << "\"design\":\"" << json_escape(ctx_.design_name.empty() ? (mod ? mod->name : "(none)") : ctx_.design_name) << "\",";
    oss << "\"library\":\"" << json_escape(ctx_.library ? ctx_.library->name : "(none)") << "\",";
    oss << "\"wire_load\":\"" << json_escape(rep ? rep->active_wire_load : "") << "\",";
    oss << "\"total_cells\":" << (mod ? mod->cells.size() : 0) << ",";
    oss << "\"total_wires\":" << (mod ? mod->wires.size() : 0) << ",";
    oss << "\"comb_cells\":" << (rep ? rep->comb_cells : 0) << ",";
    oss << "\"seq_cells\":" << (rep ? rep->seq_cells : 0) << ",";
    oss << "\"macro_cells\":" << (rep ? rep->macro_cells : 0) << ",";
    oss << "\"total_area\":" << json_num(rep ? rep->total_area : 0.0) << ",";
    oss << "\"comb_area\":" << json_num(rep ? rep->comb_area : 0.0) << ",";
    oss << "\"seq_area\":" << json_num(rep ? rep->seq_area : 0.0) << ",";
    oss << "\"macro_area\":" << json_num(rep ? rep->macro_area : 0.0) << ",";
    oss << "\"clock_period_ns\":" << json_num(rep ? rep->clock_period_ns : 0.0) << ",";
    oss << "\"min_slack_ns\":" << json_num(rep ? rep->min_slack_ns : 0.0) << ",";
    oss << "\"wns_ns\":" << json_num(rep ? rep->wns_ns : 0.0) << ",";
    oss << "\"tns_ns\":" << json_num(rep ? rep->tns_ns : 0.0) << ",";
    oss << "\"violating_endpoints\":" << (rep ? rep->violating_endpoints : 0) << ",";
    oss << "\"total_endpoints\":" << (rep ? rep->total_endpoints : 0) << ",";

    // Slack histogram (24 uniform bins across endpoint slacks).
    oss << "\"histogram\":[";
    if (rep && !rep->endpoint_slacks.empty()) {
        double lo = std::numeric_limits<double>::infinity();
        double hi = -std::numeric_limits<double>::infinity();
        for (const auto& kv : rep->endpoint_slacks) {
            if (!std::isfinite(kv.second) || std::abs(kv.second) > 1e5) continue;
            lo = std::min(lo, kv.second);
            hi = std::max(hi, kv.second);
        }
        if (std::isfinite(lo) && std::isfinite(hi)) {
            if (hi - lo < 1e-4) { lo -= 0.05; hi += 0.05; }
            constexpr int kBins = 24;
            std::vector<uint32_t> counts(kBins, 0);
            double step = (hi - lo) / kBins;
            for (const auto& kv : rep->endpoint_slacks) {
                if (!std::isfinite(kv.second) || std::abs(kv.second) > 1e5) continue;
                int b = std::clamp(static_cast<int>((kv.second - lo) / step), 0, kBins - 1);
                counts[b]++;
            }
            for (int b = 0; b < kBins; ++b) {
                if (b > 0) oss << ",";
                oss << "{\"lo\":" << json_num(lo + b * step)
                    << ",\"hi\":" << json_num(lo + (b + 1) * step)
                    << ",\"count\":" << counts[b] << "}";
            }
        }
    }
    oss << "],";

    // Hierarchy groups sorted by area descending.
    std::vector<size_t> gorder(overview_groups_.size());
    for (size_t i = 0; i < gorder.size(); ++i) gorder[i] = i;
    std::sort(gorder.begin(), gorder.end(), [&](size_t a, size_t b) {
        return overview_groups_[a].area > overview_groups_[b].area;
    });
    oss << "\"hierarchy\":[";
    for (size_t i = 0; i < std::min<size_t>(gorder.size(), 20); ++i) {
        const auto& g = overview_groups_[gorder[i]];
        if (i > 0) oss << ",";
        oss << "{\"name\":\"" << json_escape(g.name)
            << "\",\"cells\":" << g.cell_count
            << ",\"area\":" << json_num(g.area) << "}";
    }
    oss << "],";

    // Top standard-cell types by count.
    oss << "\"top_cells\":[";
    if (rep) {
        std::vector<std::pair<std::string, uint32_t>> tc(rep->cell_counts.begin(), rep->cell_counts.end());
        std::sort(tc.begin(), tc.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < std::min<size_t>(tc.size(), 16); ++i) {
            if (i > 0) oss << ",";
            oss << "{\"type\":\"" << json_escape(tc[i].first)
                << "\",\"count\":" << tc[i].second << "}";
        }
    }
    oss << "],\"path_groups\":[";
    if (rep) {
        for (size_t i = 0; i < rep->path_groups.size(); ++i) {
            const auto& pg = rep->path_groups[i];
            if (i > 0) oss << ",";
            oss << "{\"name\":\"" << json_escape(pg.name) << "\""
                << ",\"weight\":" << json_num(pg.weight)
                << ",\"min_slack_ns\":" << json_num(pg.min_slack_ns)
                << ",\"wns_ns\":" << json_num(pg.wns_ns)
                << ",\"tns_ns\":" << json_num(pg.tns_ns)
                << ",\"violating\":" << pg.violating_endpoints
                << ",\"endpoints\":" << pg.total_endpoints << "}";
        }
    }
    oss << "]}";
    return oss.str();
}

std::string GuiServer::build_paths_json(uint32_t max_paths, const std::string& group_filter) {
    std::lock_guard<std::mutex> lk(mu_);
    const sta::StaReport* rep = ctx_.sta_report;
    std::ostringstream oss;
    oss << "{\"paths\":[";
    if (rep) {
        const std::vector<sta::TimingPath>* src = &rep->top_paths;
        if (!group_filter.empty()) {
            const auto* pg = rep->find_path_group(group_filter);
            src = pg ? &pg->top_paths : nullptr;
        }
        if (src) {
            size_t lim = std::min<size_t>(max_paths, src->size());
            for (size_t i = 0; i < lim; ++i) {
                const auto& tp = (*src)[i];
                if (i > 0) oss << ",";
                oss << "{\"index\":" << i
                    << ",\"startpoint\":\"" << json_escape(tp.startpoint) << "\""
                    << ",\"endpoint\":\"" << json_escape(tp.endpoint) << "\""
                    << ",\"clock\":\"" << json_escape(tp.clock_name) << "\""
                    << ",\"group\":\"" << json_escape(tp.path_group) << "\""
                    << ",\"period_ns\":" << json_num(tp.clock_period_ns)
                    << ",\"arrival_ns\":" << json_num(tp.data_arrival_ns)
                    << ",\"required_ns\":" << json_num(tp.data_required_ns)
                    << ",\"slack_ns\":" << json_num(tp.slack_ns)
                    << ",\"levels\":" << tp.steps.size()
                    << ",\"steps\":[";
                for (size_t s = 0; s < tp.steps.size(); ++s) {
                    const auto& st = tp.steps[s];
                    if (s > 0) oss << ",";
                    oss << "{\"cell\":\"" << json_escape(st.cell_name) << "\""
                        << ",\"type\":\"" << json_escape(st.cell_type) << "\""
                        << ",\"signal\":\"" << json_escape(st.signal_name) << "\""
                        << ",\"delay_ns\":" << json_num(st.stage_delay_ns)
                        << ",\"wire_delay_ns\":" << json_num(st.wire_delay_ns)
                        << ",\"arrival_ns\":" << json_num(st.arrival_ns)
                        << ",\"load_pf\":" << json_num(st.load_cap_pf)
                        << ",\"slew_ns\":" << json_num(st.output_slew_ns)
                        << ",\"edge\":\"" << st.transition << "\"}";
                }
                oss << "]}";
            }
        }
    }
    oss << "]}";
    return oss.str();
}

std::string GuiServer::build_cone_json(int path_idx, const std::string& cell_query, int depth,
                                       const std::string& group_filter,
                                       const std::vector<uint32_t>& extra_cells,
                                       int expand_in_cell,
                                       int expand_out_cell) {
    std::lock_guard<std::mutex> lk(mu_);
    const ir::Module* mod = ctx_.top_module;
    const sta::StaReport* rep = ctx_.sta_report;
    if (!mod) return "{\"nodes\":[],\"edges\":[]}";

    // Map cell name -> cell index, and wire bit -> driving cell & sink cells.
    std::unordered_map<std::string, uint32_t> name_to_cell;
    name_to_cell.reserve(mod->cells.size());
    for (uint32_t ci = 0; ci < mod->cells.size(); ++ci) {
        name_to_cell[mod->cells[ci].name] = ci;
    }

    auto bit_key = [](ir::WireId wid, uint32_t bit) -> uint64_t {
        return (static_cast<uint64_t>(wid) << 32) | static_cast<uint64_t>(bit);
    };

    std::unordered_map<uint64_t, uint32_t> bit_driver;
    std::unordered_map<uint64_t, std::vector<uint32_t>> bit_sinks;
    for (uint32_t ci = 0; ci < mod->cells.size(); ++ci) {
        const auto& c = mod->cells[ci];
        for (const auto& [pname, sig] : c.ports) {
            bool is_out = is_cell_output_port(c, pname, ctx_.library);
            for (const auto& b : sig.to_bits()) {
                if (b.is_const()) continue;
                uint64_t k = bit_key(*b.wire, b.offset);
                if (is_out) bit_driver[k] = ci;
                else bit_sinks[k].push_back(ci);
            }
        }
    }

    // Propagate driver/sink maps across module continuous assignments so primary ports
    // aliased through internal wires resolve cleanly to their driving/receiving cells.
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& conn : mod->connections) {
            auto lbits = conn.lhs.to_bits();
            auto rbits = conn.rhs.to_bits();
            size_t n = std::min(lbits.size(), rbits.size());
            for (size_t k = 0; k < n; ++k) {
                if (lbits[k].is_const() || rbits[k].is_const()) continue;
                uint64_t lk = bit_key(*lbits[k].wire, lbits[k].offset);
                uint64_t rk = bit_key(*rbits[k].wire, rbits[k].offset);
                auto dit = bit_driver.find(rk);
                if (dit != bit_driver.end() && !bit_driver.count(lk)) bit_driver[lk] = dit->second;
                auto sit = bit_sinks.find(lk);
                if (sit != bit_sinks.end()) {
                    auto& dst = bit_sinks[rk];
                    for (uint32_t sc : sit->second) dst.push_back(sc);
                }
            }
        }
    }

    // Index primary input/output port bits for In-to-Reg / Reg-to-Out schematic port pins.
    struct PortPinInfo {
        std::string name;
        bool is_output = false;
        uint64_t bit_k = 0;
    };
    std::unordered_map<std::string, PortPinInfo> port_by_name;
    std::unordered_map<uint64_t, PortPinInfo> port_by_bit;
    for (const auto& w : mod->wires) {
        if (!w.is_port()) continue;
        bool is_out = (w.port_dir == ir::PortDir::Output || w.port_dir == ir::PortDir::InOut);
        bool is_in  = (w.port_dir == ir::PortDir::Input);
        if (!is_out && !is_in) continue;
        for (uint32_t b = 0; b < w.width; ++b) {
            std::string pnm = (w.width == 1) ? w.name : (w.name + "[" + std::to_string(b) + "]");
            uint64_t bk = bit_key(w.id, b);
            PortPinInfo info{pnm, is_out, bk};
            port_by_name[pnm] = info;
            port_by_bit[bk] = info;
        }
    }

    struct ConePortNode {
        std::string name;
        bool is_output = false;
        uint64_t bit_k = 0;
        bool on_path = false;
        double slack = 999.0;
        double arrival = 0.0;
    };
    std::vector<ConePortNode> port_nodes;
    std::unordered_set<uint64_t> added_port_bits;
    auto add_port_node = [&](const PortPinInfo& info, bool on_path, double slack, double arr) {
        if (!added_port_bits.insert(info.bit_k).second) {
            for (auto& pn : port_nodes) {
                if (pn.bit_k == info.bit_k && on_path) {
                    pn.on_path = true;
                    pn.slack = slack;
                    pn.arrival = arr;
                }
            }
            return;
        }
        port_nodes.push_back({info.name, info.is_output, info.bit_k, on_path, slack, arr});
    };
    auto find_port_by_name = [&](const std::string& nm) -> const PortPinInfo* {
        auto it = port_by_name.find(nm);
        if (it != port_by_name.end()) return &it->second;
        if (nm.size() > 3 && nm.compare(nm.size() - 3, 3, "[0]") == 0) {
            auto it2 = port_by_name.find(nm.substr(0, nm.size() - 3));
            if (it2 != port_by_name.end()) return &it2->second;
        }
        return nullptr;
    };

    // Seed cells from critical path or searched cell name.
    std::unordered_set<uint32_t> selected;
    std::unordered_set<uint32_t> on_path_cells;
    std::vector<uint32_t> path_order;
    uint32_t capture_cell_id = ir::kInvalidId;
    std::string title;

    if (!cell_query.empty()) {
        auto it = name_to_cell.find(cell_query);
        if (it != name_to_cell.end()) {
            selected.insert(it->second);
            on_path_cells.insert(it->second);
            title = "Cone around " + cell_query;
        } else {
            // Fallback substring match.
            for (uint32_t ci = 0; ci < mod->cells.size(); ++ci) {
                if (mod->cells[ci].name.find(cell_query) != std::string::npos) {
                    selected.insert(ci);
                    on_path_cells.insert(ci);
                    title = "Cone around " + mod->cells[ci].name;
                    break;
                }
            }
        }
    } else if (rep) {
        const std::vector<sta::TimingPath>* src = &rep->top_paths;
        if (!group_filter.empty()) {
            const auto* pg = rep->find_path_group(group_filter);
            if (pg) src = &pg->top_paths;
        }
        if (src && !src->empty()) {
            int pidx = std::clamp(path_idx < 0 ? 0 : path_idx, 0, static_cast<int>(src->size()) - 1);
            const auto& tp = (*src)[static_cast<size_t>(pidx)];
            title = "Timing Path #" + std::to_string(pidx + 1) +
                    (tp.path_group.empty() ? "" : (" [" + tp.path_group + "]")) +
                    " (" + tp.startpoint + " -> " + tp.endpoint + ")";
            auto add_name = [&](const std::string& nm) {
                std::string base = nm;
                size_t slash = base.find('/');
                if (slash != std::string::npos) base = base.substr(0, slash);
                auto it = name_to_cell.find(base);
                if (it != name_to_cell.end()) {
                    selected.insert(it->second);
                    on_path_cells.insert(it->second);
                    path_order.push_back(it->second);
                }
            };
            if (const auto* pi = find_port_by_name(tp.startpoint)) {
                add_port_node(*pi, true, tp.slack_ns, 0.0);
            } else {
                add_name(tp.startpoint);
            }
            for (const auto& st : tp.steps) add_name(st.cell_name);
            if (const auto* po = find_port_by_name(tp.endpoint)) {
                add_port_node(*po, true, tp.slack_ns, tp.data_arrival_ns);
            } else {
                add_name(tp.endpoint);
                if (!path_order.empty()) capture_cell_id = path_order.back();
            }
            // For critical path views, default to depth=1 neighbor context so side loads/inputs show cleanly.
            if (depth > 1 && selected.size() > 12) depth = 1;
        }
    }

    if (selected.empty()) {
        // Fallback: first up to 40 cells if no STA paths exist yet.
        title = mod->name + " (top cells)";
        for (uint32_t ci = 0; ci < std::min<uint32_t>(40, static_cast<uint32_t>(mod->cells.size())); ++ci) {
            selected.insert(ci);
        }
    }

    // Bounded BFS expansion (fanin + fanout) capped at 240 cells for crisp schematic readability.
    constexpr size_t kMaxConeCells = 240;
    constexpr size_t kMaxInteractiveCells = 480;
    std::vector<uint32_t> frontier(selected.begin(), selected.end());
    for (int d = 0; d < depth && selected.size() < kMaxConeCells; ++d) {
        std::vector<uint32_t> next_f;
        for (uint32_t ci : frontier) {
            const auto& c = mod->cells[ci];
            for (const auto& [pname, sig] : c.ports) {
                bool is_out = is_cell_output_port(c, pname, ctx_.library);
                for (const auto& b : sig.to_bits()) {
                    if (b.is_const()) continue;
                    uint64_t k = bit_key(*b.wire, b.offset);
                    if (!is_out) {
                        auto dit = bit_driver.find(k);
                        if (dit != bit_driver.end() && selected.size() < kMaxConeCells) {
                            if (selected.insert(dit->second).second) next_f.push_back(dit->second);
                        }
                    } else {
                        auto sit = bit_sinks.find(k);
                        if (sit != bit_sinks.end()) {
                            // Cap fanout expansion per net so a high-fanout clock/reset doesn't flood the cone.
                            size_t added = 0;
                            for (uint32_t sc : sit->second) {
                                if (added >= 8 || selected.size() >= kMaxConeCells) break;
                                if (selected.insert(sc).second) {
                                    next_f.push_back(sc);
                                    added++;
                                }
                            }
                        }
                    }
                }
            }
        }
        frontier = std::move(next_f);
    }

    // Preserve user-expanded cells from interactive off-page stub clicks.
    for (uint32_t ci : extra_cells) {
        if (ci < mod->cells.size() && selected.size() < kMaxInteractiveCells) {
            selected.insert(ci);
        }
    }
    if (expand_in_cell >= 0 && static_cast<size_t>(expand_in_cell) < mod->cells.size()) {
        uint32_t ci = static_cast<uint32_t>(expand_in_cell);
        selected.insert(ci);
        const auto& c = mod->cells[ci];
        for (const auto& [pname, sig] : c.ports) {
            if (is_cell_output_port(c, pname, ctx_.library)) continue;
            for (const auto& b : sig.to_bits()) {
                if (b.is_const()) continue;
                uint64_t k = bit_key(*b.wire, b.offset);
                auto dit = bit_driver.find(k);
                if (dit != bit_driver.end() && selected.size() < kMaxInteractiveCells) {
                    selected.insert(dit->second);
                }
            }
        }
    }
    if (expand_out_cell >= 0 && static_cast<size_t>(expand_out_cell) < mod->cells.size()) {
        uint32_t ci = static_cast<uint32_t>(expand_out_cell);
        selected.insert(ci);
        const auto& c = mod->cells[ci];
        size_t added = 0;
        for (const auto& [pname, sig] : c.ports) {
            if (!is_cell_output_port(c, pname, ctx_.library)) continue;
            for (const auto& b : sig.to_bits()) {
                if (b.is_const()) continue;
                uint64_t k = bit_key(*b.wire, b.offset);
                auto sit = bit_sinks.find(k);
                if (sit != bit_sinks.end()) {
                    for (uint32_t sc : sit->second) {
                        if (added >= 16 || selected.size() >= kMaxInteractiveCells) break;
                        if (selected.insert(sc).second) added++;
                    }
                }
            }
        }
    }

    // Build subgraph edges among selected cells + attached primary ports.
    std::vector<uint32_t> sel_vec(selected.begin(), selected.end());
    std::sort(sel_vec.begin(), sel_vec.end());
    std::unordered_map<uint32_t, int> cell_to_node;
    for (size_t i = 0; i < sel_vec.size(); ++i) cell_to_node[sel_vec[i]] = static_cast<int>(i);

    // Also attach directly connected non-clock/reset primary output/input ports (capped at 16)
    // so boundary cells clearly display their chip I/O connections.
    auto is_global_ctrl_port = [](const std::string& nm) {
        std::string lo = nm;
        for (char& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return lo == "clock" || lo == "clk" || lo == "reset" || lo == "rst" || lo == "rst_n" ||
               lo == "resetn" || lo == "aresetn";
    };
    constexpr size_t kMaxExtraPorts = 16;
    size_t extra_ports = 0;
    for (uint32_t ci : sel_vec) {
        if (extra_ports >= kMaxExtraPorts) break;
        const auto& c = mod->cells[ci];
        for (const auto& [pname, sig] : c.ports) {
            bool is_out = is_cell_output_port(c, pname, ctx_.library);
            for (const auto& b : sig.to_bits()) {
                if (b.is_const()) continue;
                uint64_t k = bit_key(*b.wire, b.offset);
                auto pit = port_by_bit.find(k);
                if (pit == port_by_bit.end()) continue;
                if (pit->second.is_output != is_out) continue;
                if (!pit->second.is_output && is_global_ctrl_port(pit->second.name)) continue;
                if (!added_port_bits.count(k) && extra_ports < kMaxExtraPorts) {
                    double slk = (rep && ci < rep->cell_slack.size()) ? rep->cell_slack[ci] : 999.0;
                    double arr = (rep && ci < rep->cell_arrival.size()) ? rep->cell_arrival[ci] : 0.0;
                    add_port_node(pit->second, false, slk, arr);
                    extra_ports++;
                }
            }
        }
    }

    const size_t cell_count = sel_vec.size();
    const size_t total_nodes = cell_count + port_nodes.size();

    struct SubEdge {
        int src;
        int dst;
        std::string net;
        bool on_path;
    };
    std::vector<SubEdge> edges;
    std::set<std::pair<int, int>> edge_seen;
    std::vector<std::vector<int>> adj(total_nodes);
    std::vector<std::vector<int>> radj(total_nodes);
    std::vector<int> indeg(total_nodes, 0);

    for (size_t i = 0; i < cell_count; ++i) {
        uint32_t ci = sel_vec[i];
        const auto& c = mod->cells[ci];
        for (const auto& [pname, sig] : c.ports) {
            if (!is_cell_output_port(c, pname, ctx_.library)) continue;
            for (const auto& b : sig.to_bits()) {
                if (b.is_const()) continue;
                uint64_t k = bit_key(*b.wire, b.offset);
                auto sit = bit_sinks.find(k);
                if (sit == bit_sinks.end()) continue;
                for (uint32_t sc : sit->second) {
                    auto nit = cell_to_node.find(sc);
                    if (nit == cell_to_node.end() || nit->second == static_cast<int>(i)) continue;
                    int u = static_cast<int>(i);
                    int v = nit->second;
                    if (!edge_seen.insert({u, v}).second) continue;
                    // Avoid creating back-edges into sequential launch/capture flops that break DAG layering.
                    bool onp = on_path_cells.count(ci) && on_path_cells.count(sc);
                    std::string net_nm = (*b.wire < mod->wires.size()) ? mod->wires[*b.wire].name : "";
                    // Break Q -> ... -> D self-hold feedback loops from the path's capture flop
                    // so the capture flop always lays out cleanly at the rightmost column.
                    if (ci == capture_cell_id) {
                        edges.push_back({u, v, net_nm, false});
                        continue;
                    }
                    edges.push_back({u, v, net_nm, onp});
                    if (classify_cell(mod->cells[sc], ctx_.library) != 1 || onp) {
                        adj[u].push_back(v);
                        radj[v].push_back(u);
                        indeg[v]++;
                    }
                }
            }
        }
    }

    // Wire primary input/output port nodes to their connected cone cells.
    for (size_t pi = 0; pi < port_nodes.size(); ++pi) {
        const auto& pn = port_nodes[pi];
        int pnode = static_cast<int>(cell_count + pi);
        if (!pn.is_output) {
            auto sit = bit_sinks.find(pn.bit_k);
            if (sit != bit_sinks.end()) {
                for (uint32_t sc : sit->second) {
                    auto nit = cell_to_node.find(sc);
                    if (nit == cell_to_node.end()) continue;
                    int v = nit->second;
                    if (!edge_seen.insert({pnode, v}).second) continue;
                    bool onp = pn.on_path && on_path_cells.count(sc);
                    edges.push_back({pnode, v, pn.name, onp});
                    adj[pnode].push_back(v);
                    radj[v].push_back(pnode);
                    indeg[v]++;
                }
            }
        } else {
            int drv_node = -1;
            uint32_t drv_ci = 0;
            auto dit = bit_driver.find(pn.bit_k);
            if (dit != bit_driver.end()) {
                auto nit = cell_to_node.find(dit->second);
                if (nit != cell_to_node.end()) {
                    drv_node = nit->second;
                    drv_ci = dit->second;
                }
            }
            if (drv_node < 0 && pn.on_path && !path_order.empty()) {
                auto nit = cell_to_node.find(path_order.back());
                if (nit != cell_to_node.end()) {
                    drv_node = nit->second;
                    drv_ci = path_order.back();
                }
            }
            if (drv_node >= 0 && edge_seen.insert({drv_node, pnode}).second) {
                bool onp = pn.on_path && on_path_cells.count(drv_ci);
                edges.push_back({drv_node, pnode, pn.name, onp});
                adj[drv_node].push_back(pnode);
                radj[pnode].push_back(drv_node);
                indeg[pnode]++;
            }
        }
    }

    // Left-to-right Sugiyama topological layering (Kahn's longest-path rank).
    std::vector<int> level(total_nodes, 0);
    std::queue<int> q;
    for (size_t i = 0; i < total_nodes; ++i) {
        if (indeg[i] == 0) q.push(static_cast<int>(i));
    }
    while (!q.empty()) {
        int u = q.front();
        q.pop();
        for (int v : adj[u]) {
            level[v] = std::max(level[v], level[u] + 1);
            if (--indeg[v] == 0) q.push(v);
        }
    }

    // Group nodes by level and run 2 barycenter passes to minimize wire crossings.
    int max_lvl = 0;
    for (int l : level) max_lvl = std::max(max_lvl, l);
    std::vector<std::vector<int>> layers(static_cast<size_t>(max_lvl) + 1);
    for (size_t i = 0; i < total_nodes; ++i) {
        layers[static_cast<size_t>(level[i])].push_back(static_cast<int>(i));
    }
    // Put on-path nodes vertically centered and sort neighbors by predecessor barycenter.
    std::vector<double> order_pos(total_nodes, 0.0);
    auto update_pos = [&]() {
        for (const auto& ly : layers) {
            for (size_t r = 0; r < ly.size(); ++r) order_pos[ly[r]] = static_cast<double>(r);
        }
    };
    update_pos();
    for (int iter = 0; iter < 2; ++iter) {
        for (size_t l = 1; l < layers.size(); ++l) {
            std::sort(layers[l].begin(), layers[l].end(), [&](int a, int b) {
                auto bary = [&](int u) {
                    if (radj[u].empty()) return order_pos[u];
                    double s = 0.0;
                    for (int p : radj[u]) s += order_pos[p];
                    return s / static_cast<double>(radj[u].size());
                };
                return bary(a) < bary(b);
            });
            update_pos();
        }
    }

    // Assign pixel coordinates in schematic world space.
    const float col_pitch = 230.0f;
    const float row_pitch = 88.0f;
    const float box_w = 152.0f;
    const float box_h = 46.0f;
    std::vector<float> nx(total_nodes, 0.0f), ny(total_nodes, 0.0f);
    for (size_t l = 0; l < layers.size(); ++l) {
        const auto& ly = layers[l];
        float total_h = static_cast<float>(ly.size()) * row_pitch;
        float y0 = -total_h * 0.5f;
        for (size_t r = 0; r < ly.size(); ++r) {
            int u = ly[r];
            nx[u] = static_cast<float>(l) * col_pitch;
            ny[u] = y0 + static_cast<float>(r) * row_pitch;
        }
    }

    std::ostringstream oss;
    oss << "{\"title\":\"" << json_escape(title) << "\",\"nodes\":[";
    for (size_t i = 0; i < cell_count; ++i) {
        uint32_t ci = sel_vec[i];
        const auto& c = mod->cells[ci];
        uint8_t cat = classify_cell(c, ctx_.library);
        double slack = (rep && ci < rep->cell_slack.size()) ? rep->cell_slack[ci] : 0.0;
        double arr   = (rep && ci < rep->cell_arrival.size()) ? rep->cell_arrival[ci] : 0.0;
        double dly   = (rep && ci < rep->cell_delay.size()) ? rep->cell_delay[ci] : 0.0;
        double slew  = (rep && ci < rep->cell_slew.size()) ? rep->cell_slew[ci] : 0.0;
        double load  = (rep && ci < rep->cell_load.size()) ? rep->cell_load[ci] : 0.0;
        if (!std::isfinite(slack) || std::abs(slack) > 1e5) slack = 999.0;

        // Count upstream drivers and downstream sinks outside this cone slice for off-page stub badges.
        std::unordered_set<uint32_t> hid_in_cells, hid_out_cells;
        uint32_t hid_in_ports = 0, hid_out_ports = 0;
        for (const auto& [pname, sig] : c.ports) {
            bool is_out = is_cell_output_port(c, pname, ctx_.library);
            for (const auto& b : sig.to_bits()) {
                if (b.is_const()) continue;
                uint64_t k = bit_key(*b.wire, b.offset);
                if (!is_out) {
                    auto dit = bit_driver.find(k);
                    if (dit != bit_driver.end()) {
                        if (dit->second != ci && !selected.count(dit->second)) {
                            hid_in_cells.insert(dit->second);
                        }
                    } else {
                        auto pit = port_by_bit.find(k);
                        if (pit != port_by_bit.end() && !pit->second.is_output &&
                            !added_port_bits.count(k) && !is_global_ctrl_port(pit->second.name)) {
                            hid_in_ports++;
                        }
                    }
                } else {
                    auto sit = bit_sinks.find(k);
                    if (sit != bit_sinks.end()) {
                        for (uint32_t sc : sit->second) {
                            if (sc != ci && !selected.count(sc)) hid_out_cells.insert(sc);
                        }
                    }
                    auto pit = port_by_bit.find(k);
                    if (pit != port_by_bit.end() && pit->second.is_output && !added_port_bits.count(k)) {
                        hid_out_ports++;
                    }
                }
            }
        }
        uint32_t hidden_in  = static_cast<uint32_t>(hid_in_cells.size()) + hid_in_ports;
        uint32_t hidden_out = static_cast<uint32_t>(hid_out_cells.size()) + hid_out_ports;

        if (i > 0) oss << ",";
        oss << "{\"id\":" << i
            << ",\"cell_id\":" << ci
            << ",\"name\":\"" << json_escape(c.name) << "\""
            << ",\"type\":\"" << json_escape(c.type_name.empty() ? std::string(ir::cell_kind_name(c.kind)) : c.type_name) << "\""
            << ",\"cat\":" << static_cast<int>(cat)
            << ",\"vt\":\"" << cell_vt_class(c.type_name) << "\""
            << ",\"x\":" << json_num(nx[i])
            << ",\"y\":" << json_num(ny[i])
            << ",\"w\":" << json_num(cat == 2 ? box_w * 1.25 : box_w)
            << ",\"h\":" << json_num(cat == 2 ? box_h * 1.35 : box_h)
            << ",\"level\":" << level[i]
            << ",\"slack\":" << json_num(slack)
            << ",\"arrival\":" << json_num(arr)
            << ",\"delay\":" << json_num(dly)
            << ",\"slew\":" << json_num(slew)
            << ",\"load\":" << json_num(load)
            << ",\"hidden_in\":" << hidden_in
            << ",\"hidden_out\":" << hidden_out
            << ",\"on_path\":" << (on_path_cells.count(ci) ? "true" : "false")
            << "}";
    }
    for (size_t pi = 0; pi < port_nodes.size(); ++pi) {
        const auto& pn = port_nodes[pi];
        size_t nid = cell_count + pi;
        if (nid > 0) oss << ",";
        double slk = (std::isfinite(pn.slack) && std::abs(pn.slack) <= 1e5) ? pn.slack : 999.0;
        oss << "{\"id\":" << nid
            << ",\"cell_id\":-1"
            << ",\"name\":\"" << json_escape(pn.name) << "\""
            << ",\"type\":\"" << (pn.is_output ? "OUT PORT" : "IN PORT") << "\""
            << ",\"cat\":" << (pn.is_output ? 4 : 3)
            << ",\"vt\":\"PORT\""
            << ",\"x\":" << json_num(nx[nid])
            << ",\"y\":" << json_num(ny[nid])
            << ",\"w\":" << json_num(box_w)
            << ",\"h\":" << json_num(box_h)
            << ",\"level\":" << level[nid]
            << ",\"slack\":" << json_num(slk)
            << ",\"arrival\":" << json_num(pn.arrival)
            << ",\"delay\":0,\"slew\":0,\"load\":0,\"hidden_in\":0,\"hidden_out\":0"
            << ",\"on_path\":" << (pn.on_path ? "true" : "false")
            << "}";
    }
    oss << "],\"edges\":[";
    for (size_t e = 0; e < edges.size(); ++e) {
        if (e > 0) oss << ",";
        oss << "{\"src\":" << edges[e].src
            << ",\"dst\":" << edges[e].dst
            << ",\"net\":\"" << json_escape(edges[e].net) << "\""
            << ",\"on_path\":" << (edges[e].on_path ? "true" : "false") << "}";
    }
    oss << "]}";
    return oss.str();
}

std::string GuiServer::build_overview_meta_json() {
    std::lock_guard<std::mutex> lk(mu_);
    rebuild_overview_locked();
    std::ostringstream oss;
    oss << "{\"cell_count\":" << overview_cells_.size()
        << ",\"min_slack\":" << json_num(overview_min_slack_)
        << ",\"max_slack\":" << json_num(overview_max_slack_)
        << ",\"groups\":[";
    for (size_t i = 0; i < overview_groups_.size(); ++i) {
        const auto& g = overview_groups_[i];
        if (i > 0) oss << ",";
        oss << "{\"id\":" << i
            << ",\"name\":\"" << json_escape(g.name) << "\""
            << ",\"x\":" << json_num(g.x)
            << ",\"y\":" << json_num(g.y)
            << ",\"w\":" << json_num(g.w)
            << ",\"h\":" << json_num(g.h)
            << ",\"cells\":" << g.cell_count
            << ",\"area\":" << json_num(g.area) << "}";
    }
    oss << "]}";
    return oss.str();
}

std::vector<uint8_t> GuiServer::build_overview_binary(const std::string& color_mode) {
    std::lock_guard<std::mutex> lk(mu_);
    rebuild_overview_locked();
    // 5 floats per cell: [x, y, w, h, color_scalar] -> direct WebGL2 instanced VBO upload!
    const size_t n = overview_cells_.size();
    std::vector<uint8_t> buf(n * 5 * sizeof(float));
    float* out = reinterpret_cast<float*>(buf.data());
    const float g_denom = std::max(1.0f, static_cast<float>(overview_groups_.size()));
    for (size_t i = 0; i < n; ++i) {
        const auto& oc = overview_cells_[i];
        out[i * 5 + 0] = oc.x;
        out[i * 5 + 1] = oc.y;
        out[i * 5 + 2] = oc.w;
        out[i * 5 + 3] = oc.h;
        if (color_mode == "type") {
            out[i * 5 + 4] = static_cast<float>(oc.category) / 2.0f;
        } else if (color_mode == "hier") {
            out[i * 5 + 4] = static_cast<float>(oc.group_id) / g_denom;
        } else {
            out[i * 5 + 4] = oc.slack_norm;
        }
    }
    return buf;
}

std::string GuiServer::build_pick_json(float x, float y) {
    std::lock_guard<std::mutex> lk(mu_);
    rebuild_overview_locked();
    const ir::Module* mod = ctx_.top_module;
    const sta::StaReport* rep = ctx_.sta_report;
    if (!mod || overview_cells_.empty()) return "{\"found\":false}";

    // Find closest cell enclosing (x, y).
    int best = -1;
    float best_d2 = std::numeric_limits<float>::infinity();
    for (size_t i = 0; i < overview_cells_.size(); ++i) {
        const auto& oc = overview_cells_[i];
        if (x >= oc.x && x <= oc.x + oc.w && y >= oc.y && y <= oc.y + oc.h) {
            best = static_cast<int>(i);
            break;
        }
        float cx = oc.x + oc.w * 0.5f;
        float cy = oc.y + oc.h * 0.5f;
        float d2 = (cx - x) * (cx - x) + (cy - y) * (cy - y);
        if (d2 < best_d2) { best_d2 = d2; best = static_cast<int>(i); }
    }
    if (best < 0) return "{\"found\":false}";

    const auto& oc = overview_cells_[static_cast<size_t>(best)];
    const auto& c = mod->cells[oc.cell_id];
    double slack = (rep && oc.cell_id < rep->cell_slack.size()) ? rep->cell_slack[oc.cell_id] : 0.0;
    double arr   = (rep && oc.cell_id < rep->cell_arrival.size()) ? rep->cell_arrival[oc.cell_id] : 0.0;
    double dly   = (rep && oc.cell_id < rep->cell_delay.size()) ? rep->cell_delay[oc.cell_id] : 0.0;
    std::ostringstream oss;
    oss << "{\"found\":true,\"cell_id\":" << oc.cell_id
        << ",\"name\":\"" << json_escape(c.name) << "\""
        << ",\"type\":\"" << json_escape(c.type_name) << "\""
        << ",\"group\":\"" << json_escape(overview_groups_[oc.group_id].name) << "\""
        << ",\"slack\":" << json_num(std::isfinite(slack) && std::abs(slack) < 1e5 ? slack : 999.0)
        << ",\"arrival\":" << json_num(arr)
        << ",\"delay\":" << json_num(dly) << "}";
    return oss.str();
}

std::string GuiServer::build_search_json(const std::string& query, uint32_t limit) {
    std::lock_guard<std::mutex> lk(mu_);
    const ir::Module* mod = ctx_.top_module;
    const sta::StaReport* rep = ctx_.sta_report;
    std::ostringstream oss;
    oss << "{\"results\":[";
    if (mod && !query.empty()) {
        std::string ql = query;
        std::transform(ql.begin(), ql.end(), ql.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        uint32_t found = 0;
        for (uint32_t ci = 0; ci < mod->cells.size() && found < limit; ++ci) {
            const auto& c = mod->cells[ci];
            std::string nl = c.name;
            std::transform(nl.begin(), nl.end(), nl.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            std::string tl = c.type_name;
            std::transform(tl.begin(), tl.end(), tl.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (nl.find(ql) != std::string::npos || tl.find(ql) != std::string::npos) {
                if (found > 0) oss << ",";
                double slack = (rep && ci < rep->cell_slack.size()) ? rep->cell_slack[ci] : 0.0;
                oss << "{\"cell_id\":" << ci
                    << ",\"name\":\"" << json_escape(c.name) << "\""
                    << ",\"type\":\"" << json_escape(c.type_name) << "\""
                    << ",\"slack\":" << json_num(std::isfinite(slack) && std::abs(slack) < 1e5 ? slack : 999.0) << "}";
                found++;
            }
        }
    }
    oss << "]}";
    return oss.str();
}

namespace {

void collect_sig_wires(const ir::SigSpec& sig, std::unordered_set<ir::WireId>& out) {
    for (const auto& ch : sig.chunks()) {
        if (ch.is_wire()) out.insert(*ch.wire);
    }
}

void collect_proc_stmts(const std::vector<ir::ProcStmt>& stmts,
                        std::unordered_set<ir::WireId>& reads,
                        std::unordered_set<ir::WireId>& writes) {
    for (const auto& st : stmts) {
        if (std::holds_alternative<ir::ProcAssign>(st)) {
            const auto& a = std::get<ir::ProcAssign>(st);
            collect_sig_wires(a.lhs, writes);
            collect_sig_wires(a.rhs, reads);
        } else if (const auto& sw = std::get<std::unique_ptr<ir::ProcSwitch>>(st)) {
            collect_sig_wires(sw->cond, reads);
            for (const auto& cs : sw->cases) {
                for (const auto& cmp : cs.compare) collect_sig_wires(cmp, reads);
                collect_proc_stmts(cs.body, reads, writes);
            }
        }
    }
}

bool is_global_ctrl_name(const std::string& nm) {
    std::string lo = nm;
    for (char& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return lo == "clock" || lo == "clk" || lo == "reset" || lo == "rst" || lo == "rst_n" ||
           lo == "resetn" || lo == "aresetn" || lo == "gclk";
}

std::string to_lower_copy(const std::string& s) {
    std::string r = s;
    for (char& ch : r) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return r;
}

} // namespace

HierDesign capture_hierarchy(const ir::Design& design, const tech::LibertyLibrary* lib) {
    HierDesign hd;
    const ir::Module* top = design.top();
    if (!top) return hd;
    hd.top_name = top->name;

    struct EndpointRef {
        int kind; // 0=in_port, 1=child_inst, 2=local_cell, 3=out_port
        int idx;
        bool operator==(const EndpointRef& o) const = default;
    };

    // Cap stored local cells and edges per module so giant flat SoC modules stay sub-millisecond.
    constexpr size_t kMaxLocalCellsPerMod = 256;
    constexpr size_t kMaxEdgesPerMod      = 4000;

    for (const auto& mod : design.modules) {
        HierModule hm;
        hm.name         = mod.name;
        hm.rtl_def_name = mod.rtl_def_name.empty() ? mod.name : mod.rtl_def_name;

        std::unordered_map<ir::WireId, std::vector<EndpointRef>> wire_drivers;
        std::unordered_map<ir::WireId, std::vector<EndpointRef>> wire_sinks;

        int in_port_idx = 0, out_port_idx = 0;
        for (ir::WireId wid : mod.port_wires()) {
            const auto& w = mod.wires[wid];
            hm.ports.push_back(HierPort{w.name, w.port_dir, w.width});
            if (w.port_dir == ir::PortDir::Input) {
                wire_drivers[wid].push_back({0, in_port_idx++});
            } else if (w.port_dir == ir::PortDir::Output || w.port_dir == ir::PortDir::InOut) {
                wire_sinks[wid].push_back({3, out_port_idx++});
                if (w.port_dir == ir::PortDir::InOut) {
                    wire_drivers[wid].push_back({0, in_port_idx++});
                }
            }
        }

        // Index submodule instances and local RTL cells.
        for (const auto& c : mod.cells) {
            if (c.kind == ir::CellKind::Instance) {
                const int inst_idx = static_cast<int>(hm.instances.size());
                const ir::Module* child_mod = design.find_module(c.type_name);
                hm.instances.push_back(HierInst{c.name, c.type_name, child_mod == nullptr});
                for (const auto& [pname, sig] : c.ports) {
                    bool is_out = false;
                    if (child_mod) {
                        if (auto cw = child_mod->find_wire(pname)) {
                            auto dir = child_mod->wires[*cw].port_dir;
                            is_out = (dir == ir::PortDir::Output || dir == ir::PortDir::InOut);
                        }
                    } else {
                        is_out = is_cell_output_port(c, pname, lib);
                    }
                    std::unordered_set<ir::WireId> wids;
                    collect_sig_wires(sig, wids);
                    for (ir::WireId wid : wids) {
                        if (is_out) wire_drivers[wid].push_back({1, inst_idx});
                        else wire_sinks[wid].push_back({1, inst_idx});
                    }
                }
            } else {
                hm.total_local_cells++;
                uint8_t cat = classify_cell(c, lib);
                if (cat == 1) hm.local_seq_cells++;
                if (hm.local_cells.size() < kMaxLocalCellsPerMod) {
                    const int lc_idx = static_cast<int>(hm.local_cells.size());
                    std::string tname = c.type_name.empty()
                                            ? std::string(ir::cell_kind_name(c.kind))
                                            : c.type_name;
                    uint32_t wbits = 1;
                    if (c.has_port("Y")) wbits = std::max(1u, c.port("Y").width());
                    else if (c.has_port("Q")) wbits = std::max(1u, c.port("Q").width());
                    hm.local_cells.push_back(HierLocalCell{c.name, tname, cat, wbits});
                    for (const auto& [pname, sig] : c.ports) {
                        bool is_out = is_cell_output_port(c, pname, lib);
                        std::unordered_set<ir::WireId> wids;
                        collect_sig_wires(sig, wids);
                        for (ir::WireId wid : wids) {
                            if (is_out) wire_drivers[wid].push_back({2, lc_idx});
                            else wire_sinks[wid].push_back({2, lc_idx});
                        }
                    }
                }
            }
        }

        // Summarize behavioral processes (always_ff / always_comb / always_latch) as local RTL blocks.
        for (size_t pi = 0; pi < mod.processes.size(); ++pi) {
            const auto& pr = mod.processes[pi];
            std::unordered_set<ir::WireId> reads, writes;
            collect_proc_stmts(pr.root_body, reads, writes);
            bool is_ff = false, is_latch = false;
            for (const auto& sy : pr.syncs) {
                collect_sig_wires(sy.signal, reads);
                if (sy.kind == ir::SyncKind::Posedge || sy.kind == ir::SyncKind::Negedge) is_ff = true;
                else if (sy.kind == ir::SyncKind::High || sy.kind == ir::SyncKind::Low) is_latch = true;
                for (const auto& act : sy.actions) {
                    collect_sig_wires(act.lhs, writes);
                    collect_sig_wires(act.rhs, reads);
                }
            }
            const bool is_seq = is_ff || is_latch;
            hm.total_local_cells++;
            if (is_seq) hm.local_seq_cells++;
            if (hm.local_cells.size() < kMaxLocalCellsPerMod) {
                const int lc_idx = static_cast<int>(hm.local_cells.size());
                std::string pname = pr.name.empty()
                                        ? ((is_ff ? "always_ff_" : (is_latch ? "always_latch_" : "always_comb_")) +
                                           std::to_string(pi))
                                        : pr.name;
                std::string tname = is_ff ? "DFF_PROC" : (is_latch ? "LATCH_PROC" : "COMB_PROC");
                hm.local_cells.push_back(HierLocalCell{pname, tname, static_cast<uint8_t>(is_seq ? 1 : 0), 1});
                for (ir::WireId wid : writes) wire_drivers[wid].push_back({2, lc_idx});
                for (ir::WireId wid : reads) {
                    if (!writes.count(wid)) wire_sinks[wid].push_back({2, lc_idx});
                }
            }
        }

        // Propagate wire-level aliases across continuous assignments (`assign a = b`).
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& conn : mod.connections) {
                std::unordered_set<ir::WireId> lw, rw;
                collect_sig_wires(conn.lhs, lw);
                collect_sig_wires(conn.rhs, rw);
                for (ir::WireId r : rw) {
                    auto dit = wire_drivers.find(r);
                    if (dit == wire_drivers.end()) continue;
                    // Copy first because mutating wire_drivers could rehash.
                    auto dcopy = dit->second;
                    for (ir::WireId l : lw) {
                        if (l == r) continue;
                        auto& dst = wire_drivers[l];
                        for (const auto& ep : dcopy) {
                            if (dst.size() < 8 && std::find(dst.begin(), dst.end(), ep) == dst.end()) {
                                dst.push_back(ep);
                            }
                        }
                    }
                }
                for (ir::WireId l : lw) {
                    auto sit = wire_sinks.find(l);
                    if (sit == wire_sinks.end()) continue;
                    auto scopy = sit->second;
                    for (ir::WireId r : rw) {
                        if (l == r) continue;
                        auto& dst = wire_sinks[r];
                        for (const auto& ep : scopy) {
                            if (dst.size() < 32 && std::find(dst.begin(), dst.end(), ep) == dst.end()) {
                                dst.push_back(ep);
                            }
                        }
                    }
                }
            }
        }

        // Deduplicate directed bus edges between ports, submodule instances, and local cells.
        struct EdgeKey {
            int sk, si, dk, di;
            bool operator<(const EdgeKey& o) const {
                return std::tie(sk, si, dk, di) < std::tie(o.sk, o.si, o.dk, o.di);
            }
        };
        std::map<EdgeKey, size_t> edge_map;
        for (ir::WireId wid = 0; wid < mod.wires.size(); ++wid) {
            auto dit = wire_drivers.find(wid);
            auto sit = wire_sinks.find(wid);
            if (dit == wire_drivers.end() || sit == wire_sinks.end()) continue;
            const auto& w = mod.wires[wid];
            // Skip high-fanout global clock/reset fanout nets to keep block diagrams readable.
            if (is_global_ctrl_name(w.name) && sit->second.size() > 16) continue;
            if (sit->second.size() > 64) continue;
            for (const auto& drv : dit->second) {
                for (const auto& snk : sit->second) {
                    if (drv == snk) continue;
                    EdgeKey ek{drv.kind, drv.idx, snk.kind, snk.idx};
                    auto it = edge_map.find(ek);
                    if (it != edge_map.end()) {
                        hm.edges[it->second].width = std::max(hm.edges[it->second].width, w.width);
                    } else if (hm.edges.size() < kMaxEdgesPerMod) {
                        edge_map[ek] = hm.edges.size();
                        hm.edges.push_back(HierEdge{drv.kind, drv.idx, snk.kind, snk.idx, w.name, w.width});
                    }
                }
            }
        }

        hd.modules[hm.name] = std::move(hm);
    }
    return hd;
}

void GuiServer::rebuild_hierarchy_locked() {
    if (!hier_dirty_) return;
    hier_dirty_ = false;
    hier_nodes_.clear();
    hier_path_to_idx_.clear();
    fallback_hier_ = {};

    const HierDesign* hd = ctx_.hier_design;
    if ((!hd || hd->empty()) && ctx_.live_design && ctx_.live_design->top()) {
        fallback_hier_ = capture_hierarchy(*ctx_.live_design, ctx_.library);
        if (!fallback_hier_.empty()) hd = &fallback_hier_;
    }

    // If no pre-flatten RTL snapshot exists (e.g., flat gate-level netlist loaded directly),
    // synthesize a lightweight single-module root so the Hierarchy tab still works gracefully.
    if (!hd || hd->empty()) {
        if (!ctx_.top_module) return;
        HierModule root_m;
        root_m.name = ctx_.top_module->name;
        root_m.rtl_def_name = ctx_.top_module->name;
        for (ir::WireId wid : ctx_.top_module->port_wires()) {
            const auto& w = ctx_.top_module->wires[wid];
            root_m.ports.push_back(HierPort{w.name, w.port_dir, w.width});
        }
        root_m.total_local_cells = static_cast<uint32_t>(ctx_.top_module->cells.size());
        fallback_hier_.top_name = root_m.name;
        fallback_hier_.modules[root_m.name] = std::move(root_m);
        hd = &fallback_hier_;
    }

    // 1. Expand the RTL module hierarchy into an instance tree (capped at 25,000 nodes).
    constexpr size_t kMaxTreeNodes = 25000;
    std::unordered_set<std::string> active_stack;
    auto build_node = [&](const std::string& path,
                          const std::string& inst_name,
                          const std::string& mod_name,
                          int parent_idx,
                          bool is_bb,
                          auto&& self) -> int {
        if (hier_nodes_.size() >= kMaxTreeNodes) return -1;
        const int idx = static_cast<int>(hier_nodes_.size());
        HierTreeNode tn;
        tn.path        = path;
        tn.inst_name   = inst_name;
        tn.module_name = mod_name;
        tn.parent      = parent_idx;
        tn.is_blackbox = is_bb;
        auto mit = hd->modules.find(mod_name);
        if (mit != hd->modules.end()) {
            tn.rtl_def_name    = mit->second.rtl_def_name;
            tn.local_rtl_cells = mit->second.total_local_cells;
        } else {
            tn.rtl_def_name = mod_name;
            tn.is_blackbox  = true;
        }
        hier_nodes_.push_back(std::move(tn));
        hier_path_to_idx_[path] = idx;

        if (mit != hd->modules.end() && !active_stack.count(mod_name)) {
            active_stack.insert(mod_name);
            for (const auto& inst : mit->second.instances) {
                std::string cpath = path.empty() ? inst.inst_name : (path + "/" + inst.inst_name);
                int cidx = self(cpath, inst.inst_name, inst.module_name, idx, inst.is_blackbox, self);
                if (cidx >= 0) hier_nodes_[idx].children.push_back(cidx);
            }
            active_stack.erase(mod_name);
        }
        return idx;
    };

    build_node("", hd->top_name, hd->top_name, -1, false, build_node);
    if (hier_nodes_.empty()) return;

    // 2. Roll up post-synthesis mapped cells, area, and worst slack from top_module into every tree node.
    const ir::Module* mod = ctx_.top_module;
    const sta::StaReport* rep = ctx_.sta_report;
    if (!mod) return;

    auto resolve_owner_node = [&](const ir::Cell& c) -> int {
        auto try_slash_path = [&](const std::string& s) -> int {
            if (s.empty()) return -1;
            std::string cur = s;
            while (!cur.empty()) {
                auto it = hier_path_to_idx_.find(cur);
                if (it != hier_path_to_idx_.end()) return it->second;
                size_t sl = cur.rfind('/');
                if (sl == std::string::npos) break;
                cur.resize(sl);
            }
            return -1;
        };
        if (!c.rtl_hier_name.empty()) {
            int hit = try_slash_path(c.rtl_hier_name);
            if (hit >= 0) return hit;
        }
        // Convert flattened "__" separator in cell names into "/" hierarchy path segments.
        if (c.name.find("__") != std::string::npos) {
            std::string s;
            s.reserve(c.name.size());
            for (size_t i = 0; i < c.name.size(); ++i) {
                if (i + 1 < c.name.size() && c.name[i] == '_' && c.name[i + 1] == '_') {
                    s.push_back('/');
                    ++i;
                } else {
                    s.push_back(c.name[i]);
                }
            }
            int hit = try_slash_path(s);
            if (hit >= 0) return hit;
        }
        if (c.name.find('/') != std::string::npos) {
            int hit = try_slash_path(c.name);
            if (hit >= 0) return hit;
        }
        return 0; // top module
    };

    for (uint32_t ci = 0; ci < mod->cells.size(); ++ci) {
        const auto& c = mod->cells[ci];
        int owner = resolve_owner_node(c);
        uint8_t cat = classify_cell(c, ctx_.library);
        double area = 0.0;
        if ((c.kind == ir::CellKind::TargetCell || c.kind == ir::CellKind::Instance) && ctx_.library) {
            if (const auto* lc = ctx_.library->find_cell(c.type_name)) area = lc->area;
        }
        double slk = 999.0;
        if (rep && ci < rep->cell_slack.size() && std::isfinite(rep->cell_slack[ci]) &&
            std::abs(rep->cell_slack[ci]) < 1e5) {
            slk = rep->cell_slack[ci];
        }
        if (hier_nodes_[owner].owned_mapped_cells.size() < 512) {
            hier_nodes_[owner].owned_mapped_cells.push_back(ci);
        }
        for (int cur = owner; cur >= 0; cur = hier_nodes_[cur].parent) {
            auto& nd = hier_nodes_[cur];
            nd.mapped_cells++;
            if (cat == 1) nd.mapped_seq_cells++;
            nd.mapped_area += area;
            if (slk < nd.worst_slack_ns) nd.worst_slack_ns = slk;
        }
    }
}

std::string GuiServer::build_hierarchy_json(const std::string& path, const std::string& filter) {
    std::lock_guard<std::mutex> lk(mu_);
    rebuild_hierarchy_locked();
    if (hier_nodes_.empty()) return "{\"found\":false,\"children\":[],\"breadcrumb\":[]}";

    const HierDesign* hd = (ctx_.hier_design && !ctx_.hier_design->empty())
                               ? ctx_.hier_design
                               : &fallback_hier_;

    // Global hierarchy search mode when `filter` is non-empty.
    if (!filter.empty()) {
        std::string fl = to_lower_copy(filter);
        std::ostringstream oss;
        oss << "{\"found\":true,\"filter\":\"" << json_escape(filter) << "\",\"matches\":[";
        uint32_t cnt = 0;
        for (const auto& nd : hier_nodes_) {
            if (cnt >= 60) break;
            if (to_lower_copy(nd.inst_name).find(fl) != std::string::npos ||
                to_lower_copy(nd.module_name).find(fl) != std::string::npos ||
                to_lower_copy(nd.path).find(fl) != std::string::npos) {
                if (cnt > 0) oss << ",";
                oss << "{\"path\":\"" << json_escape(nd.path) << "\""
                    << ",\"inst_name\":\"" << json_escape(nd.inst_name) << "\""
                    << ",\"module_name\":\"" << json_escape(nd.module_name) << "\""
                    << ",\"child_count\":" << nd.children.size()
                    << ",\"mapped_cells\":" << nd.mapped_cells
                    << ",\"mapped_area\":" << json_num(nd.mapped_area)
                    << ",\"worst_slack_ns\":" << json_num(nd.worst_slack_ns) << "}";
                cnt++;
            }
        }
        oss << "]}";
        return oss.str();
    }

    int idx = 0;
    if (auto it = hier_path_to_idx_.find(path); it != hier_path_to_idx_.end()) idx = it->second;
    const auto& nd = hier_nodes_[idx];

    auto emit_node_summary = [&](std::ostringstream& oss, const HierTreeNode& n) {
        oss << "{\"path\":\"" << json_escape(n.path) << "\""
            << ",\"inst_name\":\"" << json_escape(n.inst_name) << "\""
            << ",\"module_name\":\"" << json_escape(n.module_name) << "\""
            << ",\"rtl_def_name\":\"" << json_escape(n.rtl_def_name) << "\""
            << ",\"is_blackbox\":" << (n.is_blackbox ? "true" : "false")
            << ",\"child_count\":" << n.children.size()
            << ",\"local_rtl_cells\":" << n.local_rtl_cells
            << ",\"mapped_cells\":" << n.mapped_cells
            << ",\"mapped_seq_cells\":" << n.mapped_seq_cells
            << ",\"mapped_area\":" << json_num(n.mapped_area)
            << ",\"worst_slack_ns\":" << json_num(n.worst_slack_ns) << "}";
    };

    std::ostringstream oss;
    std::unordered_set<std::string> uniq_defs;
    for (const auto& [_, m] : hd->modules) uniq_defs.insert(m.rtl_def_name.empty() ? m.name : m.rtl_def_name);
    oss << "{\"found\":true,\"total_modules\":" << uniq_defs.size()
        << ",\"total_instances\":" << hier_nodes_.size() << ",\"node\":";
    emit_node_summary(oss, nd);

    // Ports of this module.
    oss << ",\"ports\":[";
    if (auto mit = hd->modules.find(nd.module_name); mit != hd->modules.end()) {
        for (size_t i = 0; i < mit->second.ports.size(); ++i) {
            const auto& p = mit->second.ports[i];
            if (i > 0) oss << ",";
            const char* dstr = (p.dir == ir::PortDir::Input) ? "in"
                               : (p.dir == ir::PortDir::Output ? "out" : "inout");
            oss << "{\"name\":\"" << json_escape(p.name) << "\",\"dir\":\"" << dstr
                << "\",\"width\":" << p.width << "}";
        }
    }
    oss << "],\"breadcrumb\":[";
    std::vector<int> chain;
    for (int cur = idx; cur >= 0; cur = hier_nodes_[cur].parent) chain.push_back(cur);
    std::reverse(chain.begin(), chain.end());
    for (size_t i = 0; i < chain.size(); ++i) {
        if (i > 0) oss << ",";
        const auto& c = hier_nodes_[chain[i]];
        oss << "{\"path\":\"" << json_escape(c.path) << "\""
            << ",\"inst_name\":\"" << json_escape(c.inst_name) << "\""
            << ",\"module_name\":\"" << json_escape(c.module_name) << "\"}";
    }
    oss << "],";

    // Immediate children (grouped cleanly by module_name when > 50 children so huge arrays stay fast).
    if (nd.children.size() <= 50) {
        oss << "\"grouped\":false,\"children\":[";
        for (size_t i = 0; i < nd.children.size(); ++i) {
            if (i > 0) oss << ",";
            emit_node_summary(oss, hier_nodes_[nd.children[i]]);
        }
        oss << "],\"groups\":[]}";
    } else {
        struct GrpAcc {
            std::string module_name;
            std::vector<int> members;
            uint32_t mapped_cells = 0;
            double mapped_area = 0.0;
            double worst_slack = 999.0;
        };
        std::map<std::string, GrpAcc> grps;
        for (int ci : nd.children) {
            const auto& ch = hier_nodes_[ci];
            const std::string& gkey = ch.rtl_def_name.empty() ? ch.module_name : ch.rtl_def_name;
            auto& g = grps[gkey];
            g.module_name = gkey;
            g.members.push_back(ci);
            g.mapped_cells += ch.mapped_cells;
            g.mapped_area  += ch.mapped_area;
            g.worst_slack   = std::min(g.worst_slack, ch.worst_slack_ns);
        }
        std::vector<GrpAcc> gvec;
        gvec.reserve(grps.size());
        for (auto& [_, g] : grps) gvec.push_back(std::move(g));
        std::sort(gvec.begin(), gvec.end(), [](const GrpAcc& a, const GrpAcc& b) {
            if (a.members.size() != b.members.size()) return a.members.size() > b.members.size();
            return a.module_name < b.module_name;
        });

        oss << "\"grouped\":true,\"children\":[],\"groups\":[";
        for (size_t gi = 0; gi < gvec.size(); ++gi) {
            const auto& g = gvec[gi];
            if (gi > 0) oss << ",";
            oss << "{\"module_name\":\"" << json_escape(g.module_name) << "\""
                << ",\"count\":" << g.members.size()
                << ",\"mapped_cells\":" << g.mapped_cells
                << ",\"mapped_area\":" << json_num(g.mapped_area)
                << ",\"worst_slack_ns\":" << json_num(g.worst_slack)
                << ",\"samples\":[";
            size_t lim = std::min<size_t>(40, g.members.size());
            for (size_t k = 0; k < lim; ++k) {
                if (k > 0) oss << ",";
                emit_node_summary(oss, hier_nodes_[g.members[k]]);
            }
            oss << "]}";
        }
        oss << "]}";
    }
    return oss.str();
}

std::string GuiServer::build_hier_view_json(const std::string& path,
                                            const std::string& expand_type,
                                            const std::string& view_mode) {
    std::lock_guard<std::mutex> lk(mu_);
    rebuild_hierarchy_locked();
    if (hier_nodes_.empty()) return "{\"title\":\"(empty)\",\"nodes\":[],\"edges\":[],\"breadcrumb\":[]}";

    const HierDesign* hd = (ctx_.hier_design && !ctx_.hier_design->empty())
                               ? ctx_.hier_design
                               : &fallback_hier_;
    int idx = 0;
    if (auto it = hier_path_to_idx_.find(path); it != hier_path_to_idx_.end()) idx = it->second;
    const auto& nd = hier_nodes_[idx];
    const HierModule* hm = nullptr;
    if (auto mit = hd->modules.find(nd.module_name); mit != hd->modules.end()) hm = &mit->second;

    // Build breadcrumb chain.
    std::vector<int> chain;
    for (int cur = idx; cur >= 0; cur = hier_nodes_[cur].parent) chain.push_back(cur);
    std::reverse(chain.begin(), chain.end());

    // Collect subtree mapped cells (capped at 200) to support optional "Mapped Gates" view.
    std::vector<uint32_t> subtree_cells;
    {
        std::queue<int> q;
        q.push(idx);
        while (!q.empty() && subtree_cells.size() < 200) {
            int cur = q.front();
            q.pop();
            for (uint32_t ci : hier_nodes_[cur].owned_mapped_cells) {
                if (subtree_cells.size() >= 200) break;
                subtree_cells.push_back(ci);
            }
            for (int ch : hier_nodes_[cur].children) q.push(ch);
        }
    }

    const bool has_rtl_blocks = hm && (!nd.children.empty() || !hm->local_cells.empty());
    const bool use_mapped = (view_mode == "mapped") || (!has_rtl_blocks && !subtree_cells.empty());

    auto emit_header = [&](std::ostringstream& oss, const std::string& title, const char* active_view) {
        oss << "{\"title\":\"" << json_escape(title) << "\""
            << ",\"path\":\"" << json_escape(nd.path) << "\""
            << ",\"inst_name\":\"" << json_escape(nd.inst_name) << "\""
            << ",\"module_name\":\"" << json_escape(nd.module_name) << "\""
            << ",\"view\":\"" << active_view << "\""
            << ",\"has_mapped_gates\":" << (!subtree_cells.empty() ? "true" : "false")
            << ",\"child_count\":" << nd.children.size()
            << ",\"mapped_cells\":" << nd.mapped_cells
            << ",\"mapped_area\":" << json_num(nd.mapped_area)
            << ",\"worst_slack_ns\":" << json_num(nd.worst_slack_ns)
            << ",\"breadcrumb\":[";
        for (size_t i = 0; i < chain.size(); ++i) {
            if (i > 0) oss << ",";
            const auto& c = hier_nodes_[chain[i]];
            oss << "{\"path\":\"" << json_escape(c.path) << "\""
                << ",\"inst_name\":\"" << json_escape(c.inst_name) << "\""
                << ",\"module_name\":\"" << json_escape(c.module_name) << "\"}";
        }
        oss << "],";
    };

    // ---- Mode A: Post-synthesis Mapped Standard-Cell View for this module subtree ----
    if (use_mapped && ctx_.top_module && !subtree_cells.empty()) {
        const ir::Module* mod = ctx_.top_module;
        const sta::StaReport* rep = ctx_.sta_report;
        std::sort(subtree_cells.begin(), subtree_cells.end());
        subtree_cells.erase(std::unique(subtree_cells.begin(), subtree_cells.end()), subtree_cells.end());

        std::unordered_map<uint32_t, int> cell_to_node;
        for (size_t i = 0; i < subtree_cells.size(); ++i) cell_to_node[subtree_cells[i]] = static_cast<int>(i);

        auto bit_key = [](ir::WireId wid, uint32_t bit) -> uint64_t {
            return (static_cast<uint64_t>(wid) << 32) | static_cast<uint64_t>(bit);
        };
        std::unordered_map<uint64_t, std::vector<int>> bit_sinks;
        for (size_t i = 0; i < subtree_cells.size(); ++i) {
            const auto& c = mod->cells[subtree_cells[i]];
            for (const auto& [pname, sig] : c.ports) {
                if (is_cell_output_port(c, pname, ctx_.library)) continue;
                for (const auto& b : sig.to_bits()) {
                    if (!b.is_const()) bit_sinks[bit_key(*b.wire, b.offset)].push_back(static_cast<int>(i));
                }
            }
        }
        const size_t n = subtree_cells.size();
        struct MEdge { int src, dst; std::string net; };
        std::vector<MEdge> edges;
        std::set<std::pair<int, int>> seen;
        std::vector<std::vector<int>> adj(n), radj(n);
        std::vector<int> indeg(n, 0);
        for (size_t i = 0; i < n; ++i) {
            const auto& c = mod->cells[subtree_cells[i]];
            for (const auto& [pname, sig] : c.ports) {
                if (!is_cell_output_port(c, pname, ctx_.library)) continue;
                for (const auto& b : sig.to_bits()) {
                    if (b.is_const()) continue;
                    auto sit = bit_sinks.find(bit_key(*b.wire, b.offset));
                    if (sit == bit_sinks.end()) continue;
                    std::string net_nm = (*b.wire < mod->wires.size()) ? mod->wires[*b.wire].name : "";
                    for (int v : sit->second) {
                        int u = static_cast<int>(i);
                        if (u == v || !seen.insert({u, v}).second) continue;
                        edges.push_back({u, v, net_nm});
                        if (classify_cell(mod->cells[subtree_cells[v]], ctx_.library) != 1) {
                            adj[u].push_back(v);
                            radj[v].push_back(u);
                            indeg[v]++;
                        }
                    }
                }
            }
        }
        std::vector<int> level(n, 0);
        std::queue<int> q;
        for (size_t i = 0; i < n; ++i) if (indeg[i] == 0) q.push(static_cast<int>(i));
        while (!q.empty()) {
            int u = q.front(); q.pop();
            for (int v : adj[u]) {
                level[v] = std::max(level[v], level[u] + 1);
                if (--indeg[v] == 0) q.push(v);
            }
        }
        int max_lvl = 0;
        for (int l : level) max_lvl = std::max(max_lvl, l);
        std::vector<std::vector<int>> layers(static_cast<size_t>(max_lvl) + 1);
        for (size_t i = 0; i < n; ++i) layers[static_cast<size_t>(level[i])].push_back(static_cast<int>(i));
        std::vector<float> nx(n, 0.0f), ny(n, 0.0f);
        for (size_t l = 0; l < layers.size(); ++l) {
            float y0 = -static_cast<float>(layers[l].size()) * 88.0f * 0.5f;
            for (size_t r = 0; r < layers[l].size(); ++r) {
                nx[layers[l][r]] = static_cast<float>(l) * 230.0f;
                ny[layers[l][r]] = y0 + static_cast<float>(r) * 88.0f;
            }
        }

        std::ostringstream oss;
        std::string title = (nd.path.empty() ? nd.module_name : nd.path) + " : " + nd.module_name +
                            " (Mapped Gates, showing " + std::to_string(n) + " of " +
                            std::to_string(nd.mapped_cells) + ")";
        emit_header(oss, title, "mapped");
        oss << "\"nodes\":[";
        for (size_t i = 0; i < n; ++i) {
            uint32_t ci = subtree_cells[i];
            const auto& c = mod->cells[ci];
            uint8_t cat = classify_cell(c, ctx_.library);
            double slk = (rep && ci < rep->cell_slack.size() && std::isfinite(rep->cell_slack[ci]) &&
                          std::abs(rep->cell_slack[ci]) < 1e5) ? rep->cell_slack[ci] : 999.0;
            double arr = (rep && ci < rep->cell_arrival.size()) ? rep->cell_arrival[ci] : 0.0;
            double dly = (rep && ci < rep->cell_delay.size()) ? rep->cell_delay[ci] : 0.0;
            double slw = (rep && ci < rep->cell_slew.size()) ? rep->cell_slew[ci] : 0.0;
            double ld  = (rep && ci < rep->cell_load.size()) ? rep->cell_load[ci] : 0.0;
            if (i > 0) oss << ",";
            oss << "{\"id\":" << i << ",\"cell_id\":" << ci
                << ",\"name\":\"" << json_escape(c.name) << "\""
                << ",\"type\":\"" << json_escape(c.type_name) << "\""
                << ",\"cat\":" << static_cast<int>(cat)
                << ",\"vt\":\"" << cell_vt_class(c.type_name) << "\""
                << ",\"x\":" << json_num(nx[i]) << ",\"y\":" << json_num(ny[i])
                << ",\"w\":110,\"h\":62,\"level\":" << level[i]
                << ",\"slack\":" << json_num(slk) << ",\"arrival\":" << json_num(arr)
                << ",\"delay\":" << json_num(dly) << ",\"slew\":" << json_num(slw)
                << ",\"load\":" << json_num(ld) << ",\"hidden_in\":0,\"hidden_out\":0,\"on_path\":false}";
        }
        oss << "],\"edges\":[";
        for (size_t e = 0; e < edges.size(); ++e) {
            if (e > 0) oss << ",";
            oss << "{\"src\":" << edges[e].src << ",\"dst\":" << edges[e].dst
                << ",\"net\":\"" << json_escape(edges[e].net) << "\",\"width\":1,\"on_path\":false}";
        }
        oss << "]}";
        return oss.str();
    }

    // ---- Mode B: Design Vision Hierarchical Block Schematic (Ports + Submodules + Local Logic) ----
    struct VNode {
        std::string name;
        std::string type;
        std::string target_path;  // double-click dives into this instance path
        std::string cluster_type; // non-empty for clustered repeated array blocks (click to expand)
        uint8_t cat = 5;          // 0=comb, 1=seq, 2=macro, 3=in_port, 4=out_port, 5=hier_module, 6=hier_cluster
        uint32_t width = 1;
        uint32_t child_count = 0;
        uint32_t cluster_count = 0;
        uint32_t mapped_cells = 0;
        double mapped_area = 0.0;
        double slack = 999.0;
        bool is_blackbox = false;
        int fixed_col = -1;       // 0 for input ports, -2 for output ports, -1 for auto-layered middle
    };
    std::vector<VNode> vnodes;

    // Mapping from HierEdge (kind, idx) -> schematic VNode index.
    std::unordered_map<int, int> in_port_map;
    std::unordered_map<int, int> out_port_map;
    std::unordered_map<int, int> inst_map;
    std::unordered_map<int, int> local_map;

    if (hm) {
        // 1. Add input and output ports of this module.
        int ip_idx = 0, op_idx = 0;
        for (const auto& p : hm->ports) {
            if (p.dir == ir::PortDir::Input || p.dir == ir::PortDir::InOut) {
                int nid = static_cast<int>(vnodes.size());
                in_port_map[ip_idx++] = nid;
                std::string pnm = p.width > 1 ? (p.name + "[" + std::to_string(p.width - 1) + ":0]") : p.name;
                vnodes.push_back(VNode{pnm, "IN PORT", "", "", 3, p.width, 0, 0, 0, 0.0, 999.0, false, 0});
            }
            if (p.dir == ir::PortDir::Output || p.dir == ir::PortDir::InOut) {
                int nid = static_cast<int>(vnodes.size());
                out_port_map[op_idx++] = nid;
                std::string pnm = p.width > 1 ? (p.name + "[" + std::to_string(p.width - 1) + ":0]") : p.name;
                vnodes.push_back(VNode{pnm, "OUT PORT", "", "", 4, p.width, 0, 0, 0, 0.0, 999.0, false, -2});
            }
        }

        // 2. Add child submodule instances (automatically clustering large homogeneous arrays > 12
        // by original RTL module definition name `rtl_def_name`, so uniquified instances like
        // C53_0..C53_711 collapse cleanly into a single `C53 [x712]` array block).
        std::unordered_map<std::string, uint32_t> type_counts;
        for (int ci : nd.children) {
            const auto& ch = hier_nodes_[ci];
            const std::string& def_nm = ch.rtl_def_name.empty() ? ch.module_name : ch.rtl_def_name;
            type_counts[def_nm]++;
        }

        const bool auto_cluster = nd.children.size() > 36;
        std::unordered_map<std::string, int> cluster_node_by_type;
        std::unordered_map<std::string, uint32_t> expanded_count_by_type;

        for (size_t i = 0; i < nd.children.size(); ++i) {
            const auto& ch = hier_nodes_[nd.children[i]];
            const std::string& def_nm = ch.rtl_def_name.empty() ? ch.module_name : ch.rtl_def_name;
            const bool should_cluster = auto_cluster && type_counts[def_nm] > 12 &&
                                        def_nm != expand_type;
            if (should_cluster) {
                auto it = cluster_node_by_type.find(def_nm);
                int nid = -1;
                if (it == cluster_node_by_type.end()) {
                    nid = static_cast<int>(vnodes.size());
                    cluster_node_by_type[def_nm] = nid;
                    VNode vn;
                    vn.name          = def_nm + " [x" + std::to_string(type_counts[def_nm]) + "]";
                    vn.type          = def_nm;
                    vn.target_path   = ch.path; // first instance for quick drill-down if desired
                    vn.cluster_type  = def_nm;
                    vn.cat           = 6;
                    vn.cluster_count = type_counts[def_nm];
                    vn.child_count   = static_cast<uint32_t>(ch.children.size());
                    vn.is_blackbox   = ch.is_blackbox;
                    vnodes.push_back(std::move(vn));
                } else {
                    nid = it->second;
                }
                auto& cn = vnodes[nid];
                cn.mapped_cells += ch.mapped_cells;
                cn.mapped_area  += ch.mapped_area;
                cn.slack         = std::min(cn.slack, ch.worst_slack_ns);
                inst_map[static_cast<int>(i)] = nid;
            } else {
                // When expanding a huge array type, cap individual boxes at 96 for crisp readability.
                if (def_nm == expand_type && expanded_count_by_type[def_nm] >= 96) {
                    auto it = cluster_node_by_type.find(def_nm + "__rest");
                    int nid = -1;
                    if (it == cluster_node_by_type.end()) {
                        nid = static_cast<int>(vnodes.size());
                        cluster_node_by_type[def_nm + "__rest"] = nid;
                        uint32_t rem = type_counts[def_nm] - 96;
                        VNode vn;
                        vn.name          = def_nm + " (+" + std::to_string(rem) + " more)";
                        vn.type          = def_nm;
                        vn.target_path   = ch.path;
                        vn.cluster_type  = def_nm;
                        vn.cat           = 6;
                        vn.cluster_count = rem;
                        vnodes.push_back(std::move(vn));
                    } else {
                        nid = it->second;
                    }
                    vnodes[nid].mapped_cells += ch.mapped_cells;
                    vnodes[nid].mapped_area  += ch.mapped_area;
                    vnodes[nid].slack         = std::min(vnodes[nid].slack, ch.worst_slack_ns);
                    inst_map[static_cast<int>(i)] = nid;
                    continue;
                }
                expanded_count_by_type[def_nm]++;
                int nid = static_cast<int>(vnodes.size());
                VNode vn;
                vn.name         = ch.inst_name;
                vn.type         = def_nm;
                vn.target_path  = ch.path;
                vn.cat          = ch.is_blackbox ? 2 : 5;
                vn.child_count  = static_cast<uint32_t>(ch.children.size());
                vn.mapped_cells = ch.mapped_cells;
                vn.mapped_area  = ch.mapped_area;
                vn.slack        = ch.worst_slack_ns;
                vn.is_blackbox  = ch.is_blackbox;
                vnodes.push_back(std::move(vn));
                inst_map[static_cast<int>(i)] = nid;
            }
        }

        // 3. Add local RTL cells (individual gates for leaf/small modules, or compact glue block).
        const bool show_local_individually =
            (nd.children.empty() && hm->local_cells.size() <= 140) ||
            (!nd.children.empty() && hm->local_cells.size() <= 10);
        if (show_local_individually) {
            for (size_t i = 0; i < hm->local_cells.size(); ++i) {
                const auto& lc = hm->local_cells[i];
                int nid = static_cast<int>(vnodes.size());
                VNode vn;
                vn.name  = lc.name;
                vn.type  = lc.type_name;
                vn.cat   = lc.cat;
                vn.width = lc.width;
                vn.slack = nd.worst_slack_ns;
                vnodes.push_back(std::move(vn));
                local_map[static_cast<int>(i)] = nid;
            }
        } else if (hm->total_local_cells > 0) {
            int nid = static_cast<int>(vnodes.size());
            VNode vn;
            vn.name         = hm->local_seq_cells > 0 ? "local_regs_logic" : "local_glue";
            vn.type         = hm->local_seq_cells > 0 ? "LOCAL REGS" : "GLUE LOGIC";
            vn.cat          = hm->local_seq_cells > 0 ? 1 : 0;
            vn.mapped_cells = static_cast<uint32_t>(nd.owned_mapped_cells.size());
            vn.slack        = nd.worst_slack_ns;
            vnodes.push_back(std::move(vn));
            for (size_t i = 0; i < hm->local_cells.size(); ++i) {
                local_map[static_cast<int>(i)] = nid;
            }
        }
    }

    // 4. Remap HierEdges to VNodes and deduplicate multi-bit bus connections.
    struct VEdge {
        int src = 0;
        int dst = 0;
        std::string net;
        uint32_t width = 1;
    };
    std::vector<VEdge> vedges;
    std::map<std::pair<int, int>, size_t> ve_map;
    auto resolve_ep = [&](int kind, int eidx) -> int {
        if (kind == 0) { auto it = in_port_map.find(eidx);  return it != in_port_map.end()  ? it->second : -1; }
        if (kind == 1) { auto it = inst_map.find(eidx);     return it != inst_map.end()     ? it->second : -1; }
        if (kind == 2) { auto it = local_map.find(eidx);    return it != local_map.end()    ? it->second : -1; }
        if (kind == 3) { auto it = out_port_map.find(eidx); return it != out_port_map.end() ? it->second : -1; }
        return -1;
    };
    if (hm) {
        for (const auto& he : hm->edges) {
            int u = resolve_ep(he.src_kind, he.src_idx);
            int v = resolve_ep(he.dst_kind, he.dst_idx);
            if (u < 0 || v < 0 || u == v) continue;
            auto key = std::make_pair(u, v);
            auto it = ve_map.find(key);
            if (it != ve_map.end()) {
                vedges[it->second].width = std::max(vedges[it->second].width, he.width);
            } else {
                ve_map[key] = vedges.size();
                vedges.push_back(VEdge{u, v, he.net_name, he.width});
            }
        }
    }

    // 5. Left-to-right Sugiyama topological layering with greedy Feedback Arc Set (Eades-Lin-Smyth)
    //    cycle breaking so cyclic CPU pipelines (e.g. ifu <-> ieu <-> lsu <-> priv) spread cleanly
    //    into left-to-right pipeline columns instead of piling into one vertical stack.
    const size_t vn = vnodes.size();
    std::vector<std::vector<int>> adj(vn), radj(vn);
    std::vector<int> in_from_ports(vn, 0), out_to_ports(vn, 0);
    std::vector<std::vector<int>> mid_out(vn), mid_in(vn);
    for (const auto& e : vedges) {
        if (vnodes[e.dst].fixed_col == 0 || vnodes[e.src].fixed_col == -2) continue;
        if (vnodes[e.src].fixed_col == 0 && vnodes[e.dst].fixed_col == -1) {
            in_from_ports[e.dst]++;
        } else if (vnodes[e.src].fixed_col == -1 && vnodes[e.dst].fixed_col == -2) {
            out_to_ports[e.src]++;
        } else if (vnodes[e.src].fixed_col == -1 && vnodes[e.dst].fixed_col == -1) {
            mid_out[e.src].push_back(e.dst);
            mid_in[e.dst].push_back(e.src);
        }
    }

    // Greedy Feedback Arc Set linear order over middle nodes (fixed_col == -1).
    std::vector<uint8_t> alive(vn, 0);
    std::vector<int> mid_nodes;
    for (size_t i = 0; i < vn; ++i) {
        if (vnodes[i].fixed_col == -1) {
            alive[i] = 1;
            mid_nodes.push_back(static_cast<int>(i));
        }
    }
    std::vector<int> left_seq, right_seq;
    size_t rem_count = mid_nodes.size();
    while (rem_count > 0) {
        bool peeled = false;
        // Peel pure sinks (no outgoing edges to remaining nodes) to the right.
        for (int u : mid_nodes) {
            if (!alive[u]) continue;
            int od = 0;
            for (int v : mid_out[u]) if (alive[v]) ++od;
            if (od == 0) {
                alive[u] = 0;
                --rem_count;
                right_seq.push_back(u);
                peeled = true;
            }
        }
        if (peeled) continue;
        // Peel pure sources (no incoming edges from remaining nodes) to the left.
        for (int u : mid_nodes) {
            if (!alive[u]) continue;
            int id = 0;
            for (int p : mid_in[u]) if (alive[p]) ++id;
            if (id == 0) {
                alive[u] = 0;
                --rem_count;
                left_seq.push_back(u);
                peeled = true;
            }
        }
        if (peeled) continue;
        // Break cycle: choose node with strongest net forward flow (favoring port-fed left, port-driving right).
        int best_u = -1;
        int best_score = std::numeric_limits<int>::min();
        for (int u : mid_nodes) {
            if (!alive[u]) continue;
            int od = 0, id = 0;
            for (int v : mid_out[u]) if (alive[v]) ++od;
            for (int p : mid_in[u])  if (alive[p]) ++id;
            int score = (od - id) + (in_from_ports[u] > 0 ? 3 : 0) - (out_to_ports[u] > 0 ? 3 : 0);
            if (score > best_score) {
                best_score = score;
                best_u = u;
            }
        }
        if (best_u < 0) break;
        alive[best_u] = 0;
        --rem_count;
        left_seq.push_back(best_u);
    }
    std::vector<int> topo_pos(vn, 0);
    int cur_pos = 0;
    for (int u : left_seq) topo_pos[u] = cur_pos++;
    for (auto it = right_seq.rbegin(); it != right_seq.rend(); ++it) topo_pos[*it] = cur_pos++;

    // Build guaranteed cycle-free forward DAG (retaining only edges respecting topo_pos among middle nodes).
    std::vector<int> indeg(vn, 0);
    for (const auto& e : vedges) {
        if (vnodes[e.dst].fixed_col == 0 || vnodes[e.src].fixed_col == -2) continue;
        if (vnodes[e.src].fixed_col == -1 && vnodes[e.dst].fixed_col == -1 &&
            topo_pos[e.src] >= topo_pos[e.dst]) {
            continue; // feedback edge ignored during DAG column ranking
        }
        adj[e.src].push_back(e.dst);
        radj[e.dst].push_back(e.src);
        indeg[e.dst]++;
    }
    std::vector<int> level(vn, 1);
    std::queue<int> q;
    for (size_t i = 0; i < vn; ++i) {
        if (vnodes[i].fixed_col == 0) level[i] = 0;
        if (indeg[i] == 0) q.push(static_cast<int>(i));
    }
    while (!q.empty()) {
        int u = q.front();
        q.pop();
        for (int v : adj[u]) {
            if (vnodes[v].fixed_col != 0) {
                level[v] = std::max(level[v], level[u] + 1);
            }
            if (--indeg[v] == 0) q.push(v);
        }
    }
    // Compress very deep cyclic chains into at most 4 balanced middle columns for clean aspect ratio.
    bool has_in_ports = !in_port_map.empty();
    int min_mid = std::numeric_limits<int>::max();
    int max_mid = has_in_ports ? 1 : 0;
    for (size_t i = 0; i < vn; ++i) {
        if (vnodes[i].fixed_col == -1) {
            if (has_in_ports && level[i] < 1) level[i] = 1;
            min_mid = std::min(min_mid, level[i]);
            max_mid = std::max(max_mid, level[i]);
        }
    }
    constexpr int kMaxMidCols = 4;
    if (min_mid <= max_mid && (max_mid - min_mid + 1) > kMaxMidCols && mid_nodes.size() <= 32) {
        int span = max_mid - min_mid;
        int base = has_in_ports ? 1 : 0;
        for (int u : mid_nodes) {
            level[u] = base + ((level[u] - min_mid) * (kMaxMidCols - 1) + span / 2) / span;
        }
        max_mid = base + kMaxMidCols - 1;
    }
    int max_lvl = max_mid;
    for (size_t i = 0; i < vn; ++i) {
        if (vnodes[i].fixed_col == -2) {
            level[i] = max_mid + 1;
            max_lvl  = std::max(max_lvl, level[i]);
        }
    }

    std::vector<std::vector<int>> layers(static_cast<size_t>(max_lvl) + 1);
    for (size_t i = 0; i < vn; ++i) layers[static_cast<size_t>(level[i])].push_back(static_cast<int>(i));

    // Barycenter crossing reduction on middle + output layers.
    std::vector<double> order_pos(vn, 0.0);
    auto update_pos = [&]() {
        for (const auto& ly : layers) {
            for (size_t r = 0; r < ly.size(); ++r) order_pos[ly[r]] = static_cast<double>(r);
        }
    };
    update_pos();
    for (int iter = 0; iter < 2; ++iter) {
        for (size_t l = 1; l < layers.size(); ++l) {
            if (layers[l].size() > 120) continue; // skip O(N log N) if giant flat layer
            std::sort(layers[l].begin(), layers[l].end(), [&](int a, int b) {
                auto bary = [&](int u) {
                    if (radj[u].empty()) return order_pos[u];
                    double s = 0.0;
                    for (int p : radj[u]) s += order_pos[p];
                    return s / static_cast<double>(radj[u].size());
                };
                return bary(a) < bary(b);
            });
            update_pos();
        }
    }

    // Assign clean world coordinates with generous spacing for hierarchical module boxes.
    const float col_pitch = 320.0f;
    std::vector<float> nx(vn, 0.0f), ny(vn, 0.0f), nw(vn, 160.0f), nh(vn, 72.0f);
    for (size_t i = 0; i < vn; ++i) {
        if (vnodes[i].cat == 3 || vnodes[i].cat == 4) {
            nw[i] = 68.0f; nh[i] = 28.0f;
        } else if (vnodes[i].cat == 5 || vnodes[i].cat == 6) {
            nw[i] = 236.0f; nh[i] = 96.0f;
        } else if (vnodes[i].cat == 2) {
            nw[i] = 196.0f; nh[i] = 84.0f;
        } else {
            nw[i] = 128.0f; nh[i] = 66.0f;
        }
    }
    for (size_t l = 0; l < layers.size(); ++l) {
        const auto& ly = layers[l];
        // Wrap very tall middle columns (> 18 boxes) into tidy sub-columns so expanded arrays stay compact.
        const size_t max_per_col = (l > 0 && l < layers.size() - 1 && ly.size() > 20) ? 16 : ly.size();
        const size_t sub_cols = (ly.size() + std::max<size_t>(1, max_per_col) - 1) / std::max<size_t>(1, max_per_col);
        for (size_t sc = 0; sc < sub_cols; ++sc) {
            size_t b = sc * max_per_col;
            size_t e = std::min(ly.size(), b + max_per_col);
            float col_h = 0.0f;
            for (size_t r = b; r < e; ++r) {
                col_h += (vnodes[ly[r]].cat >= 5 ? 124.0f : (vnodes[ly[r]].cat == 3 || vnodes[ly[r]].cat == 4 ? 54.0f : 94.0f));
            }
            float y_cur = -col_h * 0.5f;
            for (size_t r = b; r < e; ++r) {
                int u = ly[r];
                float pitch = (vnodes[u].cat >= 5 ? 124.0f : (vnodes[u].cat == 3 || vnodes[u].cat == 4 ? 54.0f : 94.0f));
                nx[u] = static_cast<float>(l) * col_pitch + static_cast<float>(sc) * 240.0f - nw[u] * 0.5f;
                ny[u] = y_cur + (pitch - nh[u]) * 0.5f;
                y_cur += pitch;
            }
        }
    }
    // Shift layers after any multi-subcolumn expanded layer to avoid horizontal overlap.
    float extra_x = 0.0f;
    for (size_t l = 0; l < layers.size(); ++l) {
        if (extra_x > 0.0f) {
            for (int u : layers[l]) nx[u] += extra_x;
        }
        if (l > 0 && l < layers.size() - 1 && layers[l].size() > 20) {
            size_t sub_cols = (layers[l].size() + 15) / 16;
            if (sub_cols > 1) extra_x += static_cast<float>(sub_cols - 1) * 240.0f;
        }
    }

    std::ostringstream oss;
    std::string title = (nd.path.empty() ? nd.module_name : nd.path) + " : " + nd.module_name;
    if (!expand_type.empty()) title += " (expanded " + expand_type + ")";
    emit_header(oss, title, "rtl");
    oss << "\"nodes\":[";
    for (size_t i = 0; i < vn; ++i) {
        const auto& v = vnodes[i];
        if (i > 0) oss << ",";
        oss << "{\"id\":" << i
            << ",\"cell_id\":-1"
            << ",\"name\":\"" << json_escape(v.name) << "\""
            << ",\"type\":\"" << json_escape(v.type) << "\""
            << ",\"cat\":" << static_cast<int>(v.cat)
            << ",\"vt\":\"" << (v.cat >= 5 ? "HIER" : (v.cat >= 3 ? "PORT" : "RTL")) << "\""
            << ",\"x\":" << json_num(nx[i])
            << ",\"y\":" << json_num(ny[i])
            << ",\"w\":" << json_num(nw[i])
            << ",\"h\":" << json_num(nh[i])
            << ",\"level\":" << level[i]
            << ",\"width\":" << v.width
            << ",\"target_path\":\"" << json_escape(v.target_path) << "\""
            << ",\"cluster_type\":\"" << json_escape(v.cluster_type) << "\""
            << ",\"cluster_count\":" << v.cluster_count
            << ",\"child_count\":" << v.child_count
            << ",\"mapped_cells\":" << v.mapped_cells
            << ",\"mapped_area\":" << json_num(v.mapped_area)
            << ",\"is_blackbox\":" << (v.is_blackbox ? "true" : "false")
            << ",\"slack\":" << json_num(v.slack)
            << ",\"arrival\":0,\"delay\":0,\"slew\":0,\"load\":0,\"hidden_in\":0,\"hidden_out\":0,\"on_path\":false}";
    }
    oss << "],\"edges\":[";
    for (size_t e = 0; e < vedges.size(); ++e) {
        if (e > 0) oss << ",";
        oss << "{\"src\":" << vedges[e].src
            << ",\"dst\":" << vedges[e].dst
            << ",\"net\":\"" << json_escape(vedges[e].net) << "\""
            << ",\"width\":" << vedges[e].width
            << ",\"on_path\":false}";
    }
    oss << "]}";
    return oss.str();
}

} // namespace neo::gui
