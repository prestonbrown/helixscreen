// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_dryer_entry.h"

#include "ui_ams_environment_overlay.h"
#include "ui_ams_zone_overview_overlay.h"
#include "ui_callback_helpers.h"

#include "ams_state.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "standalone_dryer.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"
#include "zone_host.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <vector>

namespace helix::ui {
namespace {

helix::Subject s_visible_subject{};
helix::Subject s_text_subject{};
char s_text_buf[32] = {};
// Always 0: the pill's drying and humidity modes are not used by this entry.
helix::Subject s_off_subject{};
helix::WidgetSubjects s_subjects{"AmsDryerEntrySubjects"};
std::vector<ObserverGuard> s_observers;
// The observers' owner argument; the handlers use no instance state.
int s_anchor = 0;

void on_change(int*, int) {
    ams_dryer_entry_refresh();
}

void attach_observers() {
    s_observers.clear();
    auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
    if (helix::subject_is_live(registry.version_subject())) {
        s_observers.push_back(observe<int>(registry.version_subject(), &s_anchor, on_change,
                                           registry.subjects_lifetime()));
    }
    auto& ams = AmsState::instance();
    if (ams.are_subjects_initialized()) {
        const SubjectLifetime life = ams.get_subjects_lifetime();
        s_observers.push_back(
            observe<int>(ams.get_slots_version_subject(), &s_anchor, on_change, life));
        s_observers.push_back(
            observe<int>(ams.get_units_dryer_version_subject(), &s_anchor, on_change, life));
    }
}

} // namespace

bool ams_dryer_entry_wanted(bool has_standalone_dryers, bool filament_system_has_zones) {
    return has_standalone_dryers && !filament_system_has_zones;
}

void ams_dryer_entry_register_callbacks() {
    register_xml_callbacks(
        {{"on_ams_dryer_entry_clicked", [](lv_event_t*) { ams_dryer_entry_open(); }}});
}

void ams_dryer_entry_init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_INT(s_visible_subject, 0, "ams_dryer_entry_visible", s_subjects);
            UI_MANAGED_SUBJECT_STRING(s_text_subject, s_text_buf, "", "ams_dryer_entry_text",
                                      s_subjects);
            UI_MANAGED_SUBJECT_INT(s_off_subject, 0, "ams_dryer_entry_off", s_subjects);
        },
        [] { s_observers.clear(); });
    attach_observers();
    ams_dryer_entry_refresh();
}

void ams_dryer_entry_refresh() {
    if (!s_subjects.initialized()) {
        return;
    }
    const bool has_dryers = !standalone_dryer::StandaloneDryerRegistry::instance().empty();
    IZoneHost* const filament_system = zone_host(printer::ZoneHostKind::FilamentSystem);
    const bool filament_zones = filament_system && !filament_system->environment_zones(-1).empty();
    const bool wanted = ams_dryer_entry_wanted(has_dryers, filament_zones);

    snprintf(s_text_buf, sizeof(s_text_buf), "%s", lv_tr("Dryers"));
    lv_subject_set_string(&s_text_subject, s_text_buf);
    if (lv_subject_get_int(&s_visible_subject) != (wanted ? 1 : 0)) {
        lv_subject_set_int(&s_visible_subject, wanted ? 1 : 0);
    }
}

void ams_dryer_entry_open() {
    const auto zones = standalone_dryer::StandaloneDryerRegistry::instance().environment_zones();
    if (zones.empty()) {
        return;
    }
    const bool one_device = std::all_of(zones.begin(), zones.end(), [&zones](const auto& z) {
        return same_device(zones.front(), z);
    });
    if (one_device) {
        open_environment_for_unit(zones.front().unit_index, printer::ZoneHostKind::Standalone);
    } else {
        get_ams_zone_overview_overlay().show(lv_screen_active(), all_environment_zones());
    }
}

} // namespace helix::ui
