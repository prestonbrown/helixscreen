// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_console_model.h"

#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "console_filter_engine.h"
#include "i_moonraker_api.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace helix::gcode_console_model {

namespace {

/// server.gcode_store rows asked for. More than kMaxLines because filtering
/// runs before trimming, and a chatty printer's temperature reports would
/// otherwise crowd the real lines out.
constexpr int kFetchCount = 100;

std::deque<Entry> s_lines;
helix::ui::ConsoleFilterEngine s_filter;
std::string s_handler_name;
std::vector<std::pair<int, Listener>> s_listeners;
int s_next_id = 0;
uint64_t s_handler_seq = 0;

// Expires at the last release, so a history reply or line queued for the tails
// applies nothing once none is listening.
AsyncLifetimeGuard s_lifetime;

void notify(Change change) {
    // A listener may release from inside its callback; look each id up again.
    std::vector<int> ids;
    ids.reserve(s_listeners.size());
    for (const auto& [id, _] : s_listeners) {
        ids.push_back(id);
    }
    for (int id : ids) {
        auto it = std::find_if(s_listeners.begin(), s_listeners.end(),
                               [id](const auto& l) { return l.first == id; });
        if (it != s_listeners.end() && it->second) {
            Listener cb = it->second;
            cb(change);
        }
    }
}

void replace_lines(const std::vector<Entry>& history) {
    s_lines.clear();
    // Filter before trimming, so noise never spends the line budget.
    for (const auto& entry : history) {
        if (ConsolePanel::accepts(entry, s_filter)) {
            s_lines.push_back(entry);
        }
    }
    while (s_lines.size() > kMaxLines) {
        s_lines.pop_front();
    }
    notify(Change::Replaced);
}

void append_line(Entry entry) {
    if (!ConsolePanel::accepts(entry, s_filter)) {
        return;
    }
    s_lines.push_back(std::move(entry));
    if (s_lines.size() > kMaxLines) {
        s_lines.pop_front();
    }
    notify(Change::Appended);
}

void subscribe(IMoonrakerAPI* api) {
    s_handler_name = "gcode_console_model_" + std::to_string(++s_handler_seq);
    api->register_method_callback("notify_gcode_response", s_handler_name,
                                  [token = s_lifetime.token()](const nlohmann::json& msg) {
                                      auto entry = ConsolePanel::entry_from_gcode_response(msg);
                                      if (!entry) {
                                          return;
                                      }
                                      token.defer("gcode_console_model::gcode_line",
                                                  [e = std::move(*entry)]() { append_line(e); });
                                  });
}

void fetch_history(IMoonrakerAPI* api) {
    api->get_gcode_store(
        kFetchCount,
        [token = s_lifetime.token()](const std::vector<GcodeStoreEntry>& stored) {
            std::vector<Entry> entries;
            entries.reserve(stored.size());
            for (const auto& s : stored) {
                entries.push_back(ConsolePanel::entry_from_store(s));
            }
            token.defer("gcode_console_model::history",
                        [entries = std::move(entries)]() { replace_lines(entries); });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[GCodeConsoleModel] gcode_store fetch failed: {}", err.message);
        });
}

void start() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        spdlog::debug("[GCodeConsoleModel] No API, tail not subscribed");
        return;
    }
    // Filter settings may have changed in the console overlay since the last
    // start, and the store fills any gap a reconnect left.
    ConsolePanel::load_firmware_filter(s_filter);
    subscribe(api);
    fetch_history(api);
}

void stop() {
    if (!s_handler_name.empty()) {
        if (IMoonrakerAPI* api = get_moonraker_api()) {
            api->unregister_method_callback("notify_gcode_response", s_handler_name);
        }
        s_handler_name.clear();
    }
    s_lifetime.invalidate();
    s_lines.clear();
}

} // namespace

int hold(Listener listener) {
    const int id = ++s_next_id;
    const bool first = s_listeners.empty();
    s_listeners.emplace_back(id, std::move(listener));
    if (first) {
        start();
    }
    return id;
}

void release(int id) {
    auto it = std::find_if(s_listeners.begin(), s_listeners.end(),
                           [id](const auto& l) { return l.first == id; });
    if (it == s_listeners.end()) {
        return;
    }
    s_listeners.erase(it);
    if (s_listeners.empty()) {
        stop();
    }
}

const std::deque<Entry>& lines() {
    return s_lines;
}

const std::string& handler_name() {
    return s_handler_name;
}

} // namespace helix::gcode_console_model
