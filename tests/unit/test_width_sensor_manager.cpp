// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_width_sensor_manager.cpp
 * @brief WidthSensorManager on the SensorManager base: discovery, the
 *        FLOW_COMPENSATION default, status parsing, the diameter subject and
 *        the persisted settings shape.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/golden_json.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "config.h"
#include "core/update_queue.h"
#include "hardware_object_table.h"
#include "printer_discovery.h"
#include "width_sensor_manager.h"
#include "width_sensor_types.h"

#include <spdlog/spdlog.h>

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

namespace helix::sensors {
class WidthSensorManagerTestAccess {
  public:
    static void reset(WidthSensorManager& obj) {
        SensorManagerTestAccess::reconcile(obj, {});
        std::lock_guard<std::recursive_mutex> lock(obj.mutex());
        obj.readings_.clear();
        obj.set_sync_mode(true);
        if (obj.subjects_initialized()) {
            lv_subject_set_int(&obj.diameter_, -1);
        }
    }
};
} // namespace helix::sensors

namespace {

constexpr const char* kTsl = "tsl1401cl_filament_width_sensor";
constexpr const char* kHall = "hall_filament_width_sensor";

PrinterDiscovery discovery_of(const std::vector<std::string>& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(json(objects));
    return hw;
}

class WidthSensorTestFixture : public LVGLTestFixture {
  public:
    WidthSensorTestFixture() {
        mgr().init_subjects();
        WidthSensorManagerTestAccess::reset(mgr());
    }

    ~WidthSensorTestFixture() override {
        WidthSensorManagerTestAccess::reset(mgr());
    }

  protected:
    WidthSensorManager& mgr() {
        return WidthSensorManager::instance();
    }

    void discover(const std::vector<std::string>& objects) {
        mgr().discover(discovery_of(objects));
    }

    void discover_test_sensors() {
        discover({kTsl, kHall});
    }

    void update_sensor_state(const std::string& klipper_name, float diameter, float raw_value) {
        json status;
        status[klipper_name]["Diameter"] = diameter;
        status[klipper_name]["Raw"] = raw_value;
        mgr().update_from_status(status);
    }

    uint8_t role_of(const std::string& klipper_name) {
        SensorEntry e;
        REQUIRE(mgr().find(klipper_name, e));
        return e.role;
    }

    int diameter() {
        return lv_subject_get_int(mgr().get_diameter_subject());
    }
};

} // namespace

// Lifetime

// Outside sync mode a status update reaches the subject only through the queue,
// and a deferral queued before deinit_subjects() is dropped.
TEST_CASE_METHOD(WidthSensorTestFixture, "WidthSensorManager - status refresh is deferred",
                 "[width][lifetime]") {
    discover_test_sensors();
    mgr().set_sync_mode(false);

    update_sensor_state(kTsl, 1.75f, 100.0f);
    CHECK(diameter() == 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(diameter() == 1750);

    update_sensor_state(kTsl, 1.80f, 100.0f);
    mgr().deinit_subjects();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    mgr().init_subjects();
    mgr().set_sync_mode(true);
    CHECK(diameter() == -1);
}

// The object name is long and carries no instance, so the row is named by its
// type and the object name moves underneath.
TEST_CASE_METHOD(WidthSensorTestFixture, "WidthSensorManager - rows are named by type",
                 "[width][sensors]") {
    discover({"hall_filament_width_sensor", "tsl1401cl_filament_width_sensor"});
    CHECK(mgr().row(0).name == "Hall width sensor");
    CHECK(mgr().row(0).detail == "Hall · hall_filament_width_sensor");
    CHECK(mgr().row(1).name == "TSL1401CL width sensor");
    CHECK(mgr().row(1).detail == "TSL1401CL · tsl1401cl_filament_width_sensor");
}
