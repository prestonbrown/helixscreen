// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "sensor_manager.h"
#include "sensor_manager_test_access.h"

#include <map>

#include "hv/json.hpp"

/// One of each sensor kind a section lists.
inline helix::PrinterDiscovery every_kind_discovery() {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"extruder", "heater_bed", "filament_switch_sensor runout", "gcode_button frontDoor",
         "gcode_button extruder_pos1", "probe", "hall_filament_width_sensor", "bme280 chamber",
         "load_cell", "temperature_sensor mcu_temp"}));
    hw.parse_config_keys(nlohmann::json{{"adxl345", nlohmann::json::object()}});
    return hw;
}

/// Brings every section's manager up in sync mode on @p hw, and puts the
/// managers, the discovery and the overlay back afterwards.
class ScopedSensorManagers {
  public:
    explicit ScopedSensorManagers(const helix::PrinterDiscovery& hw) {
        drop_overlay();
        for (auto* m : helix::sensors::sensor_managers()) {
            if (!m->settings_section()) {
                continue;
            }
            was_initialized_[m] = m->subjects_initialized();
            was_sync_[m] = helix::sensors::SensorManagerTestAccess::sync_mode(*m);
            m->init_subjects();
            m->set_sync_mode(true);
            m->discover(hw);
        }
        get_printer_state().set_hardware(hw);
        drain();
    }
    ~ScopedSensorManagers() {
        drop_overlay();
        const helix::PrinterDiscovery none;
        for (auto& [m, initialized] : was_initialized_) {
            m->discover(none);
            m->set_sync_mode(was_sync_[m]);
            if (!initialized) {
                m->deinit_subjects();
            }
        }
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
        drain();
    }
    ScopedSensorManagers(const ScopedSensorManagers&) = delete;
    ScopedSensorManagers& operator=(const ScopedSensorManagers&) = delete;

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

  private:
    static void drop_overlay() {
        drain();
        StaticPanelRegistry::instance().destroy_all();
        drain();
    }

    std::map<helix::sensors::SensorManager*, bool> was_initialized_;
    std::map<helix::sensors::SensorManager*, bool> was_sync_;
};
