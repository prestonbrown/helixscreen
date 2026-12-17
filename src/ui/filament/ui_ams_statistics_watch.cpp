// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_AMS_STATISTICS // the whole file: kept off builds without statistics

#include "ui_ams_statistics_watch.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_statistics_source.h"
#include "ams_statistics_view.h"
#include "core/error_reporting.h"
#include "core/observer_factory.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace helix::ui {
namespace {

std::vector<ObserverGuard> s_observers;
// The statistics last seen from the backend of s_generation, to tell a live crossing
// from a counter that was already over.
AmsStatistics s_seen;
uint64_t s_generation = UINT64_MAX;
// The observers' owner argument; the handler uses no instance state.
int s_anchor = 0;

void on_change(int*, int) {
    ams_statistics_watch_refresh();
}

} // namespace

void ams_statistics_watch_start() {
    s_observers.clear();
    s_seen = {};
    s_generation = UINT64_MAX;
    auto& ams = AmsState::instance();
    if (ams.are_subjects_initialized()) {
        s_observers.push_back(observe<int>(ams.get_ams_data_revision_subject(), &s_anchor,
                                           on_change, ams.get_subjects_lifetime()));
    }
    ams_statistics_watch_refresh();
}

void ams_statistics_watch_refresh() {
    auto& ams = AmsState::instance();
    AmsBackend* backend = ams.get_backend();
    IAmsStatistics* source = backend ? backend->as<IAmsStatistics>() : nullptr;
    if (ams.backend_generation() != s_generation) {
        s_generation = ams.backend_generation();
        s_seen = {};
        if (source) {
            source->refresh_statistics();
        }
    }
    const AmsStatistics now = source ? source->get_statistics() : AmsStatistics{};
    for (const std::string& id : counters_newly_over(s_seen, now)) {
        const auto it = std::find_if(now.counters.begin(), now.counters.end(),
                                     [&id](const MaintenanceCounter& c) { return c.id == id; });
        if (it != now.counters.end()) {
            NOTIFY_WARNING("{}", counter_over_message(*it));
        }
    }
    s_seen = now;
}

} // namespace helix::ui

#endif // HELIX_HAS_AMS_STATISTICS
