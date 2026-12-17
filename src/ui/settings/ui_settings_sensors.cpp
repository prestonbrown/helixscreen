// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_sensors.cpp
 * @brief Implementation of SensorSettingsOverlay and SensorRowSection
 */

#include "ui_settings_sensors.h"

#include "ui_callback_helpers.h"

#include "app_globals.h"
#include "chamber_assignment_options.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "filament_sensor_manager.h"
#include "input_sensor_manager.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace helix::settings {

using helix::ui::event_checked;
using helix::ui::event_selected;
using helix::ui::find_required;
using sensors::RowToggle;
using sensors::SensorManager;
using sensors::SensorRowView;

// SensorRowSection

namespace {

/// What a section's rows are built from: the entries, then the missing role holders.
std::vector<sensors::SensorEntry> rows_source(const SensorManager& manager) {
    auto all = manager.entries();
    for (auto& holder : manager.missing_role_holders()) {
        all.push_back(std::move(holder));
    }
    return all;
}

} // namespace

SensorRowSection::SensorRowSection(SensorManager& manager, SubjectManager& subjects)
    : SensorRows(manager.settings_section(), subjects), manager_(&manager) {}

void SensorRowSection::fill(const SensorManager& manager) {
    filled_entries_ = rows_source(manager);
    std::vector<size_t> listed = manager.settings_rows();
    // Role holders discovery no longer lists close the section, shown as not found,
    // under the same filter as the live rows.
    for (size_t i = manager.sensor_count(); i < filled_entries_.size(); ++i) {
        if (manager.listed_in_settings(filled_entries_[i])) {
            listed.push_back(i);
        }
    }
    std::vector<SensorRowView> views;
    views.reserve(listed.size());
    for (const size_t i : listed) {
        views.push_back(manager.row(i));
    }
    SensorRows::fill(views);
}

bool SensorRowSection::rows_may_have_changed() const {
    if (manager_->rows_show_readings()) {
        return true;
    }
    const auto now = rows_source(*manager_);
    return !std::equal(now.begin(), now.end(), filled_entries_.begin(), filled_entries_.end(),
                       [](const sensors::SensorEntry& a, const sensors::SensorEntry& b) {
                           return a.klipper_name == b.klipper_name &&
                                  a.display_name == b.display_name && a.type == b.type &&
                                  a.role == b.role && a.enabled == b.enabled &&
                                  a.available == b.available;
                       });
}

bool apply_sensor_role(sensors::SensorManager& manager, const std::string& klipper_name,
                       int option) {
    const auto offered = manager.offered_roles();
    if (option < 0 || static_cast<size_t>(option) >= offered.size()) {
        return false;
    }
    const uint8_t role = offered[static_cast<size_t>(option)];
    // A dropdown reports a tap on the option already chosen too: that changes nothing.
    sensors::SensorEntry current;
    bool known = manager.find(klipper_name, current);
    if (!known) {
        for (const auto& holder : manager.missing_role_holders()) {
            if (holder.klipper_name == klipper_name) {
                current = holder;
                known = true;
            }
        }
    }
    if (known && current.role == role) {
        return false;
    }
    manager.set_role(klipper_name, role);
    manager.save_settings();
    return true;
}

void apply_sensor_toggle(sensors::SensorManager& manager, const std::string& klipper_name,
                         sensors::RowToggle toggle, bool on) {
    switch (toggle) {
    case RowToggle::Enabled:
        manager.set_enabled(klipper_name, on);
        break;
    case RowToggle::Invert:
        manager.set_option(klipper_name, on);
        break;
    case RowToggle::None:
        return;
    }
    manager.save_settings();
}

void apply_filament_monitoring(bool on) {
    auto& mgr = helix::FilamentSensorManager::instance();
    mgr.set_master_enabled(on);
    mgr.save_settings();
    spdlog::info("[SensorSettings] Switch sensor master enabled: {}", on ? "ON" : "OFF");
}

void apply_door_check(bool on) {
    auto& mgr = helix::sensors::InputSensorManager::instance();
    mgr.set_door_check_enabled(on);
    mgr.save_settings();
}

void SensorRowSection::pick_role(size_t row, int option) {
    if (const Slot* s = slot(row)) {
        apply_sensor_role(*manager_, s->klipper_name, option);
    }
}

void SensorRowSection::set_toggle(size_t row, bool on) {
    if (const Slot* s = slot(row)) {
        apply_sensor_toggle(*manager_, s->klipper_name, s->toggle, on);
    }
}

void SensorRowSection::watch(std::function<void()> after_fill) {
    after_fill_ = std::move(after_fill);
    if (!manager_->subjects_initialized()) {
        return;
    }
    revision_observer_ = helix::ui::observe<int>(
        manager_->revision_subject(), this,
        [](SensorRowSection* self, int /*revision*/) {
            if (!self->rows_may_have_changed()) {
                return;
            }
            self->fill(*self->manager_);
            if (self->after_fill_) {
                self->after_fill_();
            }
        },
        manager_->subjects_lifetime());
}

void SensorRowSection::stop() {
    revision_observer_.reset();
}

// SensorSettingsOverlay

SensorSettingsOverlay::~SensorSettingsOverlay() {
    for (auto& section : sections_) {
        section->stop();
    }
}

void SensorSettingsOverlay::register_callbacks() {
    SensorRows::register_row_callbacks();
    register_xml_callbacks({
        {"on_input_door_check_changed", [](lv_event_t* e) { apply_door_check(event_checked(e)); }},
        {"on_switch_master_toggle_changed",
         [](lv_event_t* e) {
             get_sensor_settings_overlay().handle_switch_master_toggle_changed(event_checked(e));
         }},
        {"on_chamber_heater_changed",
         [](lv_event_t* e) {
             const std::string value = chamber_assignment_for_index(
                 get_sensor_settings_overlay().chamber_heater_names_, event_selected(e));
             if (!value.empty()) {
                 helix::SettingsManager::instance().set_chamber_heater_assignment(value);
                 spdlog::info("[SensorSettings] Chamber heater assignment: {}", value);
             }
         }},
        {"on_chamber_sensor_changed",
         [](lv_event_t* e) {
             const std::string value = chamber_assignment_for_index(
                 get_sensor_settings_overlay().chamber_sensor_names_, event_selected(e));
             if (!value.empty()) {
                 helix::SettingsManager::instance().set_chamber_sensor_assignment(value);
                 spdlog::info("[SensorSettings] Chamber sensor assignment: {}", value);
             }
         }},
    });
}

void SensorSettingsOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(total_count_, 0, "sensor_total_count", subjects_);
        for (auto* manager : sensors::sensor_managers()) {
            if (manager->settings_section()) {
                sections_.push_back(std::make_unique<SensorRowSection>(*manager, subjects_));
            }
        }
    });
}

lv_obj_t* SensorSettingsOverlay::create(lv_obj_t* parent) {
    if (!are_subjects_initialized()) {
        init_subjects();
    }
    refill_all();
    lv_obj_t* root = OverlayBase::create(parent);
    if (root) {
        populate_chamber_assignment();
    }
    return root;
}

void SensorSettingsOverlay::on_activate() {
    OverlayBase::on_activate();
    if (!are_subjects_initialized()) {
        init_subjects();
    }
    for (auto& section : sections_) {
        section->watch([this]() { update_total(); });
    }
    refill_all();
    populate_chamber_assignment();
}

void SensorSettingsOverlay::on_deactivating(DeactivateReason /*reason*/) {
    for (auto& section : sections_) {
        section->stop();
    }
}

SensorRowSection* SensorSettingsOverlay::section(const std::string& slug) const {
    for (const auto& s : sections_) {
        if (s->slug() == slug) {
            return s.get();
        }
    }
    return nullptr;
}

void SensorSettingsOverlay::refill_all() {
    for (auto& section : sections_) {
        section->fill(section->manager());
    }
    update_total();
}

void SensorSettingsOverlay::update_total() {
    size_t total = 0;
    // Rows listed, not sensors discovered: a manager whose every sensor belongs
    // to a filament system lists none, and its section stays hidden.
    for (const auto& section : sections_) {
        total += section->row_count();
    }
    if (lv_subject_get_int(&total_count_) != static_cast<int>(total)) {
        lv_subject_set_int(&total_count_, static_cast<int>(total));
    }
}

// CHAMBER ASSIGNMENT

ChamberAssignmentLabels chamber_assignment_labels() {
    return ChamberAssignmentLabels{lv_tr("Auto"), lv_tr("(none detected)"), lv_tr("not detected"),
                                   lv_tr("None (disable)")};
}

void SensorSettingsOverlay::populate_chamber_assignment() {
    if (!overlay_root_)
        return;

    auto& settings = helix::SettingsManager::instance();
    auto& discovery = get_printer_state().get_discovery();

    // --- Chamber Heater Dropdown ---
    lv_obj_t* heater_dd = find_required(overlay_root_, "chamber_heater_dropdown", get_name());
    if (heater_dd) {
        std::vector<std::string> assignable;
        for (const auto& heater : discovery.heaters()) {
            // Skip bed and extruder heaters — only show generic heaters
            if (heater == "heater_bed" || heater.rfind("extruder", 0) == 0) {
                continue;
            }
            assignable.push_back(heater);
        }

        auto built = build_chamber_assignment_options(
            assignable, discovery.chamber_heater_name(), settings.get_chamber_heater_assignment(),
            "heater_generic ", chamber_assignment_labels());

        lv_dropdown_set_options(heater_dd, built.options.c_str());
        lv_dropdown_set_selected(heater_dd, built.selected);

        chamber_heater_names_ = std::move(built.names);
    }

    // --- Chamber Sensor Dropdown ---
    lv_obj_t* sensor_dd = find_required(overlay_root_, "chamber_sensor_dropdown", get_name());
    if (sensor_dd) {
        // A chamber heater measures its own chamber, so discovery leaves the
        // sensor pick empty and the heater is what Auto reads. Name it: a
        // chamber that has a reading must not report none detected. The bare
        // object name carries no "temperature_sensor " prefix to strip, so it
        // reaches the label as the user's own object name.
        const std::string& detected_sensor = discovery.chamber_sensor_name().empty()
                                                 ? discovery.chamber_heater_object_name()
                                                 : discovery.chamber_sensor_name();
        auto built = build_chamber_assignment_options(
            discovery.sensors(), detected_sensor, settings.get_chamber_sensor_assignment(),
            "temperature_sensor ", chamber_assignment_labels());

        lv_dropdown_set_options(sensor_dd, built.options.c_str());
        lv_dropdown_set_selected(sensor_dd, built.selected);

        chamber_sensor_names_ = std::move(built.names);
    }
}

// EVENT HANDLERS

void SensorSettingsOverlay::handle_switch_master_toggle_changed(bool enabled) {
    apply_filament_monitoring(enabled);
}

} // namespace helix::settings
