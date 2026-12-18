// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/print_stats_model.h"

#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "i_moonraker_api.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <vector>

namespace helix::print_stats_model {
namespace {

struct State {
    int holders = 0;
    PrintHistoryTotals totals{};
    bool valid = false;
    bool in_flight = false;
    std::vector<const std::function<void()>*> listeners;
    /// Expires the replies of a request whose last tile has gone.
    AsyncLifetimeGuard requests;
};

/// Never destroyed: a reply drained during static teardown must still find it.
State& state() {
    static State* s = new State();
    return *s;
}

void notify() {
    // A listener may remove itself, or another, while it runs.
    const auto listeners = state().listeners;
    for (const auto* listener : listeners) {
        const auto& current = state().listeners;
        if (std::find(current.begin(), current.end(), listener) != current.end() && *listener)
            (*listener)();
    }
}

} // namespace

void hold() {
    ++state().holders;
}

void release() {
    State& s = state();
    if (s.holders <= 0)
        return;
    if (--s.holders > 0)
        return;
    s.requests.invalidate();
    s.in_flight = false;
    s.valid = false;
    s.totals = {};
}

void fetch_lifetime_totals() {
    State& s = state();
    if (s.in_flight)
        return;
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api)
        return;
    s.in_flight = true;
    // Both callbacks fire on the HTTP/WebSocket thread; bg_cb runs them on the main
    // thread and drops them once release() has expired the request.
    api->history().get_history_totals(
        s.requests.bg_cb("print_stats_model::get_history_totals",
                         [](const PrintHistoryTotals& totals) {
                             State& st = state();
                             st.in_flight = false;
                             st.totals = totals;
                             st.valid = true;
                             notify();
                         }),
        s.requests.bg_cb("print_stats_model::get_history_totals_error",
                         [](const MoonrakerError& error) {
                             state().in_flight = false;
                             spdlog::warn("[print_stats_model] Totals fetch failed, the lifetime "
                                          "line stays hidden: {}",
                                          error.message);
                         }));
}

const PrintHistoryTotals* lifetime_totals() {
    return state().valid ? &state().totals : nullptr;
}

void add_listener(const std::function<void()>* listener) {
    auto& listeners = state().listeners;
    if (std::find(listeners.begin(), listeners.end(), listener) == listeners.end())
        listeners.push_back(listener);
}

void remove_listener(const std::function<void()>* listener) {
    auto& listeners = state().listeners;
    listeners.erase(std::remove(listeners.begin(), listeners.end(), listener), listeners.end());
}

} // namespace helix::print_stats_model
