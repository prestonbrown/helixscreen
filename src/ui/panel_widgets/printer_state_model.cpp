// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/printer_state_model.h"

#include "ui_emergency_stop.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "helix_psram_attr.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <vector>

namespace helix::printer_state_model {

namespace {

HELIX_PSRAM_BSS helix::Subject s_status_subject{};
helix::WidgetSubjects s_subjects{"PrinterStateModelSubjects"};

std::vector<ObserverGuard> s_observers;
// The observers' owner argument; the handlers use no instance state.
int s_anchor = 0;

void on_source(int*, int) {
    refresh();
}

void attach_sources() {
    s_observers.clear();
    auto& ps = get_printer_state();
    if (!ps.are_subjects_initialized()) {
        return;
    }
    const SubjectLifetime life = ps.get_subjects_lifetime();
    for (lv_subject_t* source : {ps.network_state().get_printer_connection_state_subject(),
                                 ps.network_state().get_klippy_state_subject(),
                                 ps.print_state().get_print_lifecycle_subject()}) {
        s_observers.push_back(
            ui::observe<int>(source, &s_anchor, on_source, life, ui::Dispatch::Immediate));
    }
}

} // namespace

void init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_INT(s_status_subject, static_cast<int>(MachineStatus::Offline),
                                   "printer_machine_status", s_subjects);
        },
        [] { s_observers.clear(); });
    attach_sources();
    refresh();
}

void refresh() {
    if (!s_subjects.initialized()) {
        return;
    }
    auto& ps = get_printer_state();
    if (!ps.are_subjects_initialized()) {
        return;
    }
    // The ever-connected flag and the expected-restart window are not subjects; both change
    // only alongside a connection or Klipper transition, which is what triggers this read.
    const MachineStatus next = classify_machine_status(
        static_cast<ConnectionState>(
            lv_subject_get_int(ps.network_state().get_printer_connection_state_subject())),
        static_cast<KlippyState>(lv_subject_get_int(ps.network_state().get_klippy_state_subject())),
        ps.network_state().was_ever_connected(),
        EmergencyStopOverlay::instance().is_expected_restart(),
        ps.print_state().get_print_lifecycle());
    if (lv_subject_get_int(&s_status_subject) != static_cast<int>(next)) {
        spdlog::debug("[PrinterStateModel] machine status -> {}", static_cast<int>(next));
        lv_subject_set_int(&s_status_subject, static_cast<int>(next));
    }
}

MachineStatus status() {
    return static_cast<MachineStatus>(lv_subject_get_int(&s_status_subject));
}

lv_subject_t* status_subject() {
    return &s_status_subject;
}

SubjectLifetime lifetime() {
    return s_subjects.get_subjects_lifetime();
}

} // namespace helix::printer_state_model
