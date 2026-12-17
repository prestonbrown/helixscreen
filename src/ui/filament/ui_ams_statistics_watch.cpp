// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_statistics_watch.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_statistics_source.h"
#if HELIX_HAS_AMS_STATISTICS
#include "ams_statistics_view.h"
#endif
#include "core/error_reporting.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace helix::ui {
namespace {

helix::Subject s_available{};
helix::Subject s_over{};
helix::Subject s_over_text{};
char s_over_text_buf[48] = {};
helix::Subject s_countdown{};
char s_countdown_buf[64] = {};
helix::Subject s_countdown_shown{};
helix::WidgetSubjects s_subjects{"AmsStatisticsWatchSubjects"};
std::vector<ObserverGuard> s_observers;
LvglTimerGuard s_tick;
#if HELIX_HAS_AMS_STATISTICS
// The statistics last seen from the backend of s_generation, to tell a live crossing
// from a counter that was already over.
AmsStatistics s_seen;
uint64_t s_generation = UINT64_MAX;
#endif
// The observers' owner argument; the handlers use no instance state.
int s_anchor = 0;

void set_int(helix::Subject& subject, int value) {
    if (lv_subject_get_int(&subject) != value) {
        lv_subject_set_int(&subject, value);
    }
}

void set_text(helix::Subject& subject, const std::string& text) {
    if (text != lv_subject_get_string(&subject)) {
        lv_subject_set_string(&subject, text.c_str());
    }
}

void update_countdown();

void on_tick(lv_timer_t*) {
    update_countdown();
}

void update_countdown() {
    PauseCountdown countdown;
    if (AmsBackend* backend = AmsState::instance().get_backend()) {
        if (const auto* deadlines = backend->as<IPauseDeadlines>()) {
            countdown = deadlines->get_pause_countdown();
        }
    }
    const std::string text = pause_countdown_text(countdown);
    set_text(s_countdown, text);
    set_int(s_countdown_shown, text.empty() ? 0 : 1);
    if (text.empty()) {
        s_tick.reset();
    } else if (!s_tick) {
        s_tick.reset(lv_timer_create(on_tick, 1000, nullptr));
    }
}

#if HELIX_HAS_AMS_STATISTICS
void update_statistics() {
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
    const int over = counters_over_limit(now);
    set_int(s_available, now.available ? 1 : 0);
    set_int(s_over, over);
    set_text(s_over_text, counters_over_text(over));
}
#else
// Without statistics the subjects keep their empty values: the Device Ops row stays hidden.
void update_statistics() {}
#endif

void on_change(int*, int) {
    ams_statistics_watch_refresh();
}

} // namespace

void ams_statistics_watch_init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_INT(s_available, 0, "ams_statistics_available", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_over, 0, "ams_counters_over", s_subjects);
            UI_MANAGED_SUBJECT_STRING(s_over_text, s_over_text_buf, "", "ams_counters_over_text",
                                      s_subjects);
            UI_MANAGED_SUBJECT_STRING(s_countdown, s_countdown_buf, "", "ams_pause_countdown",
                                      s_subjects);
            UI_MANAGED_SUBJECT_INT(s_countdown_shown, 0, "ams_pause_countdown_shown", s_subjects);
        },
        [] {
            s_observers.clear();
            s_tick.reset();
#if HELIX_HAS_AMS_STATISTICS
            s_seen = {};
            s_generation = UINT64_MAX;
#endif
        });
    s_observers.clear();
    auto& ams = AmsState::instance();
    if (ams.are_subjects_initialized()) {
        s_observers.push_back(observe<int>(ams.get_ams_data_revision_subject(), &s_anchor,
                                           on_change, ams.get_subjects_lifetime()));
    }
    ams_statistics_watch_refresh();
}

void ams_statistics_watch_refresh() {
    if (!s_subjects.initialized()) {
        return;
    }
    update_statistics();
    update_countdown();
}

} // namespace helix::ui
