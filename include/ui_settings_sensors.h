// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_sensors.h
 * @brief Settings > Sensors: one section per sensor manager, every row a sensor_row
 *
 * Each SensorManager with a settings_section() gets a section in
 * sensors_overlay.xml. The section is a `<repeat count="sensor_<slug>_row_count">`
 * of sensor_row, bound to row subjects a SensorRowSection fills from the
 * manager's row(i). Rows stay live while the overlay is shown: each section
 * refills when its manager's revision subject moves.
 *
 * Extras beside the rows: the filament master toggle, the input door-check
 * toggle and the chamber assignment dropdowns (which write SettingsManager).
 *
 * @pattern Overlay (lazy init, declarative rows)
 * @threading Main thread only
 */

#pragma once

#include "ui_sensor_rows.h"

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "overlay_base.h"
#include "sensor_manager.h"
#include "subject_managed_panel.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace helix::settings {

/**
 * @brief One Settings > Sensors section: SensorRows filled from a SensorManager.
 *
 * The slug is the manager's settings_section(). A role pick maps the option index through
 * the manager's offered_roles(), never by enum value.
 */
class SensorRowSection : public SensorRows {
  public:
    SensorRowSection(sensors::SensorManager& manager, SubjectManager& subjects);

    [[nodiscard]] sensors::SensorManager& manager() const {
        return *manager_;
    }

    /// Write every listed sensor of @p manager into the row subjects.
    void fill(const sensors::SensorManager& manager);

    void pick_role(size_t row, int option) override;
    void set_toggle(size_t row, bool on) override;

    /// Refill on every revision of the manager, then call @p after_fill;
    /// stop() ends it.
    void watch(std::function<void()> after_fill);
    void stop();

  private:
    /// Whether a revision can have changed what the rows show: always for a
    /// manager whose rows show readings, else only when its entries changed.
    [[nodiscard]] bool rows_may_have_changed() const;

    sensors::SensorManager* manager_;
    std::vector<sensors::SensorEntry> filled_entries_; ///< entries the last fill() read
    ObserverGuard revision_observer_;
    std::function<void()> after_fill_;
};

/**
 * @class SensorSettingsOverlay
 * @brief Overlay listing every sensor manager's sensors
 *
 * @code
 * auto& overlay = helix::settings::get_sensor_settings_overlay();
 * overlay.show(parent_screen);
 * @endcode
 */
class SensorSettingsOverlay : public OverlayBase {
  public:
    ~SensorSettingsOverlay() override;

    /// Row, master-toggle, door-check and chamber assignment callbacks.
    void register_callbacks() override;

    /// One SensorRowSection per manager with a settings section, plus
    /// sensor_total_count.
    void init_subjects() override;

    const char* get_name() const override {
        return "Sensors";
    }
    const char* xml_component() const override {
        return "sensors_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    /// Fills every section before the XML is built, so the first expansion
    /// binds filled rows.
    lv_obj_t* create(lv_obj_t* parent) override;

    /// Refills every section and starts the live refresh.
    void on_activate() override;

    void handle_switch_master_toggle_changed(bool enabled);

    /// The section for @p slug, or nullptr (tests).
    [[nodiscard]] SensorRowSection* section(const std::string& slug) const;

  protected:
    void on_deactivating(DeactivateReason reason) override;

  private:
    void refill_all();
    /// sensor_total_count: every section's listed rows, summed (no-sensors placeholder).
    void update_total();

    /// Populate chamber assignment dropdowns from PrinterDiscovery
    void populate_chamber_assignment();

    /// Klipper object behind each chamber dropdown's option index i + 1, rebuilt
    /// with the options on every populate.
    std::vector<std::string> chamber_heater_names_;
    std::vector<std::string> chamber_sensor_names_;

    std::vector<std::unique_ptr<SensorRowSection>> sections_;
    helix::Subject total_count_{};
    /// Declared after sections_ so it deinits their subjects before they are freed.
    SubjectManager subjects_;
};

inline SensorSettingsOverlay& get_sensor_settings_overlay() {
    return lazy_global<SensorSettingsOverlay>("SensorSettingsOverlay");
}

struct ChamberAssignmentLabels;

/// Translated labels both chamber assignment dropdowns are built from.
ChamberAssignmentLabels chamber_assignment_labels();

/// What a row's role pick runs, on the screen and from a browser: option @p option of
/// @p manager's offered roles for @p klipper_name, saved. False, changing nothing, for an
/// option the manager does not offer or the role the sensor already holds.
bool apply_sensor_role(sensors::SensorManager& manager, const std::string& klipper_name,
                       int option);

/// What a row's toggle runs: enables the sensor or inverts it, as @p toggle says, saved.
void apply_sensor_toggle(sensors::SensorManager& manager, const std::string& klipper_name,
                         sensors::RowToggle toggle, bool on);

/// What the switch sensors' Enable Monitoring switch runs.
void apply_filament_monitoring(bool on);

/// What the inputs' "Warn if a door is open" switch runs.
void apply_door_check(bool on);

} // namespace helix::settings
