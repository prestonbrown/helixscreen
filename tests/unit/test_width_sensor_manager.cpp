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

#include <fstream>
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
constexpr uint8_t kNone = static_cast<uint8_t>(WidthSensorRole::NONE);
constexpr uint8_t kFlow = static_cast<uint8_t>(WidthSensorRole::FLOW_COMPENSATION);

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

TEST_CASE_METHOD(WidthSensorTestFixture, "WidthSensorManager - discovery", "[width][discovery]") {
    constexpr uint8_t kTslType = static_cast<uint8_t>(WidthSensorType::TSL1401CL);
    constexpr uint8_t kHallType = static_cast<uint8_t>(WidthSensorType::HALL);
    struct Found {
        const char* object;
        uint8_t type;
        uint8_t role;
    };
    struct Row {
        const char* name;
        std::vector<std::vector<std::string>> rounds; // successive discoveries
        std::vector<Found> found;
    };
    const Row rows[] = {
        {"TSL1401CL", {{kTsl}}, {{kTsl, kTslType, kFlow}}},
        {"Hall", {{kHall}}, {{kHall, kHallType, kFlow}}},
        {"only the first of several takes the default role",
         {{kTsl, kHall}},
         {{kTsl, kTslType, kFlow}, {kHall, kHallType, kNone}}},
        {"unrelated objects",
         {{kTsl, "filament_switch_sensor runout", "temperature_sensor chamber", "extruder"}},
         {{kTsl, kTslType, kFlow}}},
        {"an empty list clears", {{kTsl, kHall}, {}}, {}},
        {"rediscovery drops vanished sensors", {{kTsl}, {kHall}}, {{kHall, kHallType, kFlow}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        WidthSensorManagerTestAccess::reset(mgr());
        CHECK(lv_subject_get_int(mgr().count_subject()) == 0);
        for (const auto& objects : row.rounds) {
            discover(objects);
        }
        const auto entries = mgr().entries();
        REQUIRE(entries.size() == row.found.size());
        CHECK(mgr().sensor_count() == row.found.size());
        CHECK(lv_subject_get_int(mgr().count_subject()) == static_cast<int>(row.found.size()));
        for (size_t i = 0; i < row.found.size(); ++i) {
            CHECK(entries[i].klipper_name == row.found[i].object);
            CHECK(entries[i].type == row.found[i].type);
            CHECK(entries[i].role == row.found[i].role);
            CHECK(entries[i].enabled);
            CHECK(entries[i].available);
        }
    }
}

TEST_CASE_METHOD(WidthSensorTestFixture,
                 "WidthSensorManager - the default role goes to the first sensor only when no "
                 "sensor holds it",
                 "[width][discovery]") {
    discover({kHall});
    mgr().set_role(kHall, kNone);
    REQUIRE(role_of(kHall) == kNone);

    // Nothing holds the role after the survivor was cleared, so rediscovery assigns it.
    discover_test_sensors();
    CHECK(role_of(kTsl) == kFlow);
    CHECK(role_of(kHall) == kNone);

    // A holder that is not first keeps it.
    mgr().set_role(kHall, kFlow);
    discover_test_sensors();
    CHECK(role_of(kHall) == kFlow);
    CHECK(role_of(kTsl) == kNone);
}

TEST_CASE_METHOD(WidthSensorTestFixture, "WidthSensorManager - role assignment", "[width][roles]") {
    discover_test_sensors();
    CHECK(mgr().offered_roles() == std::vector<uint8_t>{kNone, kFlow});

    mgr().set_role("nonexistent_sensor", kFlow);
    CHECK(role_of(kTsl) == kFlow);
    CHECK(role_of(kHall) == kNone);

    // FLOW_COMPENSATION is exclusive: assigning it clears the previous holder.
    mgr().set_role(kHall, kFlow);
    CHECK(role_of(kTsl) == kNone);
    CHECK(role_of(kHall) == kFlow);

    mgr().set_role(kHall, kNone);
    CHECK(role_of(kTsl) == kNone);
    CHECK(role_of(kHall) == kNone);
}

TEST_CASE_METHOD(WidthSensorTestFixture,
                 "WidthSensorManager - status updates drive the diameter subject",
                 "[width][state][subjects]") {
    discover_test_sensors();
    CHECK(diameter() == 0);

    // A sensor without the role, an unknown sensor and an empty update leave it alone.
    update_sensor_state(kHall, 1.60f, 1.0f);
    json unknown;
    unknown["unknown_sensor"]["Diameter"] = 1.75f;
    mgr().update_from_status(unknown);
    mgr().update_from_status(json::object());
    CHECK(mgr().sensor_count() == 2);
    CHECK(diameter() == 0);

    update_sensor_state(kTsl, 1.75f, 12345.0f);
    CHECK(diameter() == 1750);
    update_sensor_state(kTsl, 1.82f, 54321.0f);
    CHECK(diameter() == 1820);

    // A null field from a field-restricted subscription is ignored.
    json status;
    status[kTsl]["Diameter"] = nullptr;
    status[kTsl]["Raw"] = 99.0f;
    mgr().update_from_status(status);
    CHECK(diameter() == 1820);

    mgr().set_role(kHall, kFlow);
    CHECK(diameter() == 1600);
    mgr().set_enabled(kHall, false);
    CHECK(diameter() == -1);
    mgr().set_enabled(kHall, true);
    mgr().set_role(kHall, kNone);
    CHECK(diameter() == -1);
}

// Config Persistence Tests

namespace {
json& width_slot() {
    Config* cfg = Config::get_instance();
    return cfg->get_json(cfg->df() + "width_sensors");
}

json load_width_fixture() {
    std::ifstream in(helix::test::golden_path("sensor_settings", "width"));
    REQUIRE(in.good());
    json j = json::parse(in, nullptr, false);
    REQUIRE_FALSE(j.is_discarded());
    return j;
}
} // namespace

TEST_CASE_METHOD(WidthSensorTestFixture, "WidthSensorManager - saved config reads back",
                 "[width][config]") {
    const json fixture = load_width_fixture();
    const json saved_slot = width_slot();

    // The fixture gives the role to the first sensor; the opposite assignment
    // proves load_settings() overrides the discovery default.
    json swapped = fixture;
    swapped["sensors"][0]["role"] = "none";
    swapped["sensors"][1]["role"] = "flow_compensation";

    discover_test_sensors();
    width_slot() = swapped;
    mgr().load_settings();
    CHECK(role_of(kTsl) == kNone);
    CHECK(role_of(kHall) == kFlow);

    width_slot() = fixture;
    mgr().load_settings();
    CHECK(role_of(kTsl) == kFlow);
    CHECK(role_of(kHall) == kNone);

    width_slot() = json::object();
    mgr().save_settings();
    const std::string written = width_slot().dump();
    mgr().set_enabled(kHall, false);
    mgr().save_settings();
    const json with_disabled = width_slot();
    width_slot() = saved_slot;
    INFO("expected " << fixture.dump());
    CHECK(written == fixture.dump());
    REQUIRE(with_disabled["sensors"].size() == 2);
    CHECK(with_disabled["sensors"][1]["klipper_name"] == kHall);
    CHECK(with_disabled["sensors"][1]["enabled"] == false);
}

TEST_CASE_METHOD(WidthSensorTestFixture, "WidthSensorManager - unknown saved sensor is ignored",
                 "[width][config]") {
    const json saved_slot = width_slot();
    discover_test_sensors();
    width_slot() = json{{"sensors", json::array({json{{"klipper_name", "unknown_sensor"},
                                                      {"role", "flow_compensation"}}})}};
    mgr().load_settings();
    width_slot() = saved_slot;

    CHECK(role_of(kTsl) == kFlow);
    CHECK(role_of(kHall) == kNone);
}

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

TEST_CASE("WidthSensorManager - is in the sensor registry", "[width][sensor_manager_base]") {
    const auto& managers = sensor_managers();
    CHECK(std::find(managers.begin(), managers.end(), &WidthSensorManager::instance()) !=
          managers.end());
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
