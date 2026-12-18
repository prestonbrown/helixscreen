// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PAUSE_COUNTDOWN // the whole file: the firmware links a stub that keeps the line
                              // hidden

#include "ui_ams_pause_countdown.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_statistics.h"
#include "ams_statistics_source.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"

#include <string>
#include <vector>

namespace helix::ui {
namespace {

helix::Subject s_countdown{};
char s_countdown_buf[64] = {};
helix::Subject s_countdown_shown{};
helix::WidgetSubjects s_subjects{"AmsPauseCountdownSubjects"};
std::vector<ObserverGuard> s_observers;
LvglTimerGuard s_tick;
// The observers' owner argument; the handlers use no instance state.
int s_anchor = 0;

void on_tick(lv_timer_t*) {
    ams_pause_countdown_refresh();
}

void on_change(int*, int) {
    ams_pause_countdown_refresh();
}

} // namespace

void ams_pause_countdown_init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_STRING(s_countdown, s_countdown_buf, "", "ams_pause_countdown",
                                      s_subjects);
            UI_MANAGED_SUBJECT_INT(s_countdown_shown, 0, "ams_pause_countdown_shown", s_subjects);
        },
        [] {
            s_observers.clear();
            s_tick.reset();
        });
    s_observers.clear();
    auto& ams = AmsState::instance();
    if (ams.are_subjects_initialized()) {
        s_observers.push_back(observe<int>(ams.get_ams_data_revision_subject(), &s_anchor,
                                           on_change, ams.get_subjects_lifetime()));
    }
    ams_pause_countdown_refresh();
}

void ams_pause_countdown_refresh() {
    if (!s_subjects.initialized()) {
        return;
    }
    PauseCountdown countdown;
    if (AmsBackend* backend = AmsState::instance().get_backend()) {
        if (const auto* deadlines = backend->as<IPauseDeadlines>()) {
            countdown = deadlines->get_pause_countdown();
        }
    }
    const std::string text = pause_countdown_text(countdown);
    if (text != lv_subject_get_string(&s_countdown)) {
        lv_subject_set_string(&s_countdown, text.c_str());
    }
    const int shown = text.empty() ? 0 : 1;
    if (lv_subject_get_int(&s_countdown_shown) != shown) {
        lv_subject_set_int(&s_countdown_shown, shown);
    }
    if (text.empty()) {
        s_tick.reset();
    } else if (!s_tick) {
        s_tick.reset(lv_timer_create(on_tick, 1000, nullptr));
    }
}

} // namespace helix::ui

#endif // HELIX_HAS_PAUSE_COUNTDOWN
