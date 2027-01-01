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

#include "neo/ir/design.hpp"
#include "neo/sta/sta.hpp"
#include "neo/tech/liberty.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace neo::gui {

/// Snapshot of live design/STA pointers supplied by TclShell.
/// Protected by `GuiServer`'s internal mutex while serving HTTP requests.
struct GuiContext {
    const ir::Module* top_module = nullptr;
    const tech::LibertyLibrary* library = nullptr;
    const sta::StaReport* sta_report = nullptr;
    std::string design_name;
};

/// Embedded zero-dependency HTTP/1.1 loopback server (127.0.0.1) powering
/// Neo Synthesizer's WebGL2 GPU-accelerated HTML schematic & timing GUI.
class GuiServer {
public:
    GuiServer();
    ~GuiServer();

    GuiServer(const GuiServer&) = delete;
    GuiServer& operator=(const GuiServer&) = delete;

    /// Start listening on 127.0.0.1:<port> (port=0 picks an ephemeral OS port).
    bool start(GuiContext ctx, uint16_t port = 0, std::string* err_out = nullptr);

    /// Refresh context pointers (e.g. after a new compile_ultra or STA run).
    void update_context(GuiContext ctx);

    /// Stop background HTTP listener thread cleanly.
    void stop();

    bool is_running() const { return running_.load(); }
    uint16_t port() const { return port_.load(); }
    std::string url() const;

    /// Open `url()` in the system default web browser (`open` on macOS, `xdg-open` on Linux).
    static bool open_in_browser(const std::string& url);

private:
    struct OverviewCell {
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        float slack_norm = 0.5f; // [0..1]: 0=worst violating, 0.5=0ns, 1=slack-rich
        uint32_t cell_id = 0;
        uint8_t category = 0;    // 0=comb, 1=seq, 2=macro
        uint16_t group_id = 0;
    };

    struct OverviewGroup {
        std::string name;
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        uint32_t cell_count = 0;
        double area = 0.0;
    };

    void serve_loop();
    void handle_client(int client_fd);
    void rebuild_overview_locked();

    std::string build_index_html();
    std::string build_summary_json();
    std::string build_paths_json(uint32_t max_paths, const std::string& group_filter = "");
    std::string build_cone_json(int path_idx, const std::string& cell_query, int depth,
                                const std::string& group_filter = "",
                                const std::vector<uint32_t>& extra_cells = {},
                                int expand_in_cell = -1,
                                int expand_out_cell = -1);
    std::string build_overview_meta_json();
    std::vector<uint8_t> build_overview_binary(const std::string& color_mode);
    std::string build_pick_json(float x, float y);
    std::string build_search_json(const std::string& query, uint32_t limit);

    mutable std::mutex mu_;
    GuiContext ctx_;
    bool overview_dirty_ = true;
    std::vector<OverviewCell> overview_cells_;
    std::vector<OverviewGroup> overview_groups_;
    double overview_min_slack_ = -0.2;
    double overview_max_slack_ = 1.0;

    int listen_fd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<uint16_t> port_{0};
    std::thread thread_;
};

} // namespace neo::gui
