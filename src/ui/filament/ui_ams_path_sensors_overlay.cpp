// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_path_sensors_overlay.cpp
 * @brief AmsPathSensorsOverlay: the filament path's sensors as sensor_row rows
 */

#include "ui_ams_path_sensors_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"

#include "ams_lane_nouns.h"
#include "ams_path_sensors.h"
#include "ams_state.h"
#include "core/observer_factory.h"
#include "display_numbering.h"
#include "i18n_plural.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>

namespace helix::ui {

namespace {

constexpr const char* kRowsSlug = "ams_path";

/// Where @p sensor sits on the path, translated: "Gate 2 exit", "Toolhead".
std::string place_label(const PathSensor& sensor, const std::string& lane_label) {
    char buf[96];
    switch (sensor.place) {
    case PathSensorPlace::LaneEntry:
        std::snprintf(buf, sizeof(buf), lv_tr("%s entry"), lane_label.c_str());
        return buf;
    case PathSensorPlace::LaneExit:
        std::snprintf(buf, sizeof(buf), lv_tr("%s exit"), lane_label.c_str());
        return buf;
    case PathSensorPlace::HubOutput:
        return lv_tr("Hub output");
    case PathSensorPlace::ExtruderEntry:
        return lv_tr("Extruder entry");
    case PathSensorPlace::Toolhead:
        return lv_tr("Toolhead");
    case PathSensorPlace::ToolEnd:
        return lv_tr("Toolhead exit");
    }
    return {};
}

/// The lane label for @p sensor ("Gate 2"), empty for a shared one.
std::string lane_label_for(const PathSensor& sensor) {
    if (sensor.slot < 0) {
        return {};
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    const LaneNoun noun = backend ? lane_noun_for(*backend, sensor.slot) : LaneNoun::Slot;
    return noun_text(noun) + " " + lane_number_text(sensor.slot);
}

} // namespace

std::string path_sensor_place(const PathSensor& sensor) {
    return place_label(sensor, lane_label_for(sensor));
}

namespace {

sensors::SensorRowView path_sensor_row(const PathSensor& sensor, bool is_conflict) {
    sensors::SensorRowView view;
    view.klipper_name = sensor.id;
    // Titled by place, which is how people think of a sensor; the firmware's name is the detail.
    view.name = path_sensor_place(sensor);
    view.detail = sensor.id;
    switch (sensor.state) {
    case PathSensorState::Triggered:
        view.state = lv_tr("Filament");
        break;
    case PathSensorState::Empty:
        view.state = lv_tr("Empty");
        break;
    case PathSensorState::Disabled:
        view.state = lv_tr("Disabled");
        break;
    case PathSensorState::Unknown:
        break;
    }
    if (sensor.homing_target) {
        view.state = lv_tr("Homing");
    }
    view.alert = is_conflict;
    if (sensor.can_toggle) {
        view.toggle = sensors::RowToggle::Enabled;
        view.toggle_value = sensor.state != PathSensorState::Disabled;
    }
    return view;
}

} // namespace

std::vector<sensors::SensorRowView> path_sensor_rows(const std::vector<PathSensor>& sensors,
                                                     const std::string& conflict_id) {
    std::vector<sensors::SensorRowView> views;
    views.reserve(sensors.size());
    for (const PathSensor& s : sensors) {
        views.push_back(path_sensor_row(s, !conflict_id.empty() && s.id == conflict_id));
    }
    return views;
}

PathSensorCounts path_sensor_counts(const std::vector<PathSensor>& sensors) {
    PathSensorCounts counts;
    counts.total = sensors.size();
    counts.disabled =
        static_cast<size_t>(std::count_if(sensors.begin(), sensors.end(), [](const PathSensor& s) {
            return s.state == PathSensorState::Disabled;
        }));
    return counts;
}

std::string path_sensors_summary(const std::vector<PathSensor>& sensors) {
    const PathSensorCounts counts = path_sensor_counts(sensors);
    const auto count = static_cast<unsigned long>(counts.total);
    const auto disabled = static_cast<unsigned long>(counts.disabled);
    char buf[96];
    std::snprintf(buf, sizeof(buf), tr_plural("%lu sensor", "%lu sensors", count), count);
    std::string out = buf;
    if (disabled > 0) {
        std::snprintf(buf, sizeof(buf), lv_tr("%lu disabled"), disabled);
        out += " · ";
        out += buf;
    }
    return out;
}

/// Rows whose switch enables a path sensor through AmsState.
class AmsPathSensorsOverlay::Rows : public settings::SensorRows {
  public:
    using SensorRows::SensorRows;

    void set_toggle(size_t row, bool on) override {
        const Slot* s = slot(row);
        if (!s || s->toggle != sensors::RowToggle::Enabled) {
            return;
        }
        spdlog::info("[Path Sensors] {} {}", on ? "Enabling" : "Disabling", s->klipper_name);
        const AmsError result = AmsState::instance().set_path_sensor_enabled(s->klipper_name, on);
        if (!result.success()) {
            notify_ams_error(result, lv_tr("Sensor change failed"));
        }
    }
};

AmsPathSensorsOverlay::~AmsPathSensorsOverlay() {
    version_observer_.reset();
}

void AmsPathSensorsOverlay::register_callbacks() {
    settings::SensorRows::register_row_callbacks();
    // The (i) opens and closes what the readout shows.
    register_xml_callbacks({{"on_ams_path_sensors_info_clicked", [](lv_event_t*) {
                                 auto& self = get_ams_path_sensors_overlay();
                                 const bool open = lv_subject_get_int(&self.help_open_) == 0;
                                 lv_subject_set_int(&self.help_open_, open ? 1 : 0);
                                 // The help opens above the rows, out of sight of a scrolled list.
                                 lv_obj_t* content =
                                     open ? find_required(self.overlay_root_, "overlay_content",
                                                          self.get_name())
                                          : nullptr;
                                 if (content) {
                                     lv_obj_scroll_to_y(content, 0, LV_ANIM_OFF);
                                 }
                             }}});
}

void AmsPathSensorsOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_STRING(conflict_text_, conflict_text_buf_, "",
                                  "ams_path_sensors_conflict_text", subjects_);
        UI_MANAGED_SUBJECT_INT(help_open_, 0, "ams_path_sensors_help_open", subjects_);
        rows_ = std::make_unique<Rows>(kRowsSlug, subjects_);
    });
}

lv_obj_t* AmsPathSensorsOverlay::create(lv_obj_t* parent) {
    ensure_subjects();
    // Filled before the XML is built, so the first expansion binds filled rows.
    refresh();
    return OverlayBase::create(parent);
}

void AmsPathSensorsOverlay::on_activate() {
    OverlayBase::on_activate();
    ensure_subjects();
    lv_subject_set_int(&help_open_, 0);
    version_observer_ = observe<int>(
        AmsState::instance().get_path_sensors_version_subject(), this,
        [](AmsPathSensorsOverlay* self, int) { self->refresh(); },
        AmsState::instance().get_subjects_lifetime());
    refresh();
}

void AmsPathSensorsOverlay::on_deactivating(DeactivateReason /*reason*/) {
    version_observer_.reset();
}

void AmsPathSensorsOverlay::refresh() {
    ensure_subjects();
    const AmsState& ams = AmsState::instance();
    const PathTruth& truth = ams.path_truth();
    const PathSensor* conflict = nullptr;
    if (truth.conflict_shown && truth.conflict_sensor >= 0 &&
        truth.conflict_sensor < static_cast<int>(ams.path_truth_route().size())) {
        conflict = &ams.path_truth_route()[static_cast<size_t>(truth.conflict_sensor)];
    }

    rows_->fill(path_sensor_rows(ams.path_sensors(), conflict ? conflict->id : std::string()));

    std::string text;
    if (conflict) {
        const std::string where = path_sensor_place(*conflict);
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      truth.conflict == PathConflict::TrackedPastEmpty
                          ? lv_tr("%s reads empty, but the filament should be past it.")
                          : lv_tr("%s sees filament the system does not expect there."),
                      where.c_str());
        text = buf;
    }
    if (text != lv_subject_get_string(&conflict_text_)) {
        lv_subject_set_string(&conflict_text_, text.c_str());
    }
}

} // namespace helix::ui
