// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_load_cell_manager.cpp
 * @brief Unit tests for LoadCellManager
 *
 * Discovery from Klipper object names, the SPOOL_WEIGHT role, and the weight
 * published from Moonraker status.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "config.h"
#include "core/observer_factory.h"
#include "lane_source_store.h"
#include "load_cell_manager.h"
#include "printer_discovery.h"

#include <spdlog/spdlog.h>

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

namespace helix::sensors {
class LoadCellManagerTestAccess {
  public:
    static void reset(LoadCellManager& obj) {
        obj.set_sync_mode(true);
        SensorManagerTestAccess::reconcile(obj, {});
        std::lock_guard<std::recursive_mutex> lock(obj.mutex());
        obj.readings_.clear();
        obj.deinit_subjects();
    }
};
} // namespace helix::sensors

namespace {

PrinterDiscovery discovery_of(const std::vector<std::string>& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(json(objects));
    return hw;
}

} // namespace

class LoadCellTestFixture : public LVGLTestFixture {
  public:
    LoadCellTestFixture() {
        LoadCellManagerTestAccess::reset(mgr());

        mgr().init_subjects();

        Config::get_instance()->reset_to_defaults();
        AmsState::instance().clear_external_spool_info();
    }

    ~LoadCellTestFixture() {
        LoadCellManagerTestAccess::reset(mgr());
        AmsState::instance().clear_external_spool_info();
    }

  protected:
    LoadCellManager& mgr() {
        return LoadCellManager::instance();
    }

    // Helper to discover standard test sensors using config keys (how production works)
    void discover_test_sensors() {
        std::vector<std::string> klipper_objects = {"load_cell", "load_cell spool_weight"};
        discover(klipper_objects);
    }

    void discover(const std::vector<std::string>& objects) {
        mgr().discover(discovery_of(objects));
    }

    // Helper to simulate Moonraker status update
    void update_sensor_state(const std::string& klipper_name, float force_g) {
        json status;
        status[klipper_name]["force_g"] = force_g;
        mgr().update_from_status(status);
    }

    // The resolved record, which is what every view reads.
    SlotInfo ams_state_spool_info() {
        const auto info = AmsState::instance().get_external_spool_info();
        REQUIRE(info.has_value());
        return *info;
    }

    bool has_external_spool() {
        return AmsState::instance().get_external_spool_info().has_value();
    }
};

TEST_CASE_METHOD(LoadCellTestFixture, "LoadCellManager - a sole load cell weighs the spool",
                 "[load_cell][state]") {
    for (const char* name : {"load_cell", "load_cell name_does_not_matter"}) {
        INFO(name);
        AmsState::instance().clear_external_spool_info();
        discover({});
        discover({name});
        REQUIRE(mgr().sensor_count() == 1);
        update_sensor_state(name, 300.0);
        CHECK(ams_state_spool_info().remaining_weight_g == 300.0);
    }
}

TEST_CASE_METHOD(LoadCellTestFixture,
                 "LoadCellManager - the spool cell's weight is published past 0.5 g down or 1 g up",
                 "[load_cell][state][ams]") {
    discover_test_sensors();
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    int notifications = 0;
    ObserverGuard guard = helix::ui::observe<int>(
        ams.get_external_spool_color_subject(), &notifications, [](int* n, int) { ++*n; },
        ams.get_subjects_lifetime(), helix::ui::Dispatch::Immediate);
    const auto weight = [this] { return ams_state_spool_info().remaining_weight_g; };
    const auto read = [this](float g) { update_sensor_state("load_cell spool_weight", g); };

    // A cell without the role publishes nothing.
    update_sensor_state("load_cell", 300.0);
    REQUIRE_FALSE(has_external_spool());

    const int before = notifications;
    read(300.0f);
    CHECK(notifications > before);
    CHECK(weight() == 300.0f);

    struct Row {
        float read;
        float published;
    };
    const Row rows[] = {
        {299.6f, 300.0f}, {299.5f, 299.5f}, {300.4f, 299.5f}, {300.5f, 300.5f}, {310.0f, 310.0f}};
    for (const Row& row : rows) {
        INFO("reading " << row.read);
        read(row.read);
        CHECK(weight() == row.published);
    }

    // A frame without a usable force_g keeps the published weight.
    mgr().update_from_status({{"load_cell spool_weight", json::object()}});
    mgr().update_from_status({{"load_cell spool_weight", {{"force_g", nullptr}}}});
    CHECK(weight() == 310.0f);

    // An identical frame does not push again: a planted reading survives it.
    helix::ams::Observation marker(helix::ams::ObservationSource::Metered);
    marker.remaining_weight_g = 12345.0f;
    helix::ams::ingest(helix::ams::kBypassLaneId, marker);
    read(310.0f);
    CHECK(weight() == 12345.0f);

    // A new reading shows over an earlier user edit of the weight.
    ams.clear_external_spool_info(); // drops the planted metered reading
    SlotInfo spool;
    spool.material = "PLA";
    spool.remaining_weight_g = 750.0f;
    helix::AmsStateTestAccess::seed_external_spool(spool);
    REQUIRE(weight() == 750.0f);
    read(290.0f);
    CHECK(weight() == 290.0f);
}

namespace {
constexpr uint8_t kSpool = static_cast<uint8_t>(LoadCellRole::SPOOL_WEIGHT);
constexpr uint8_t kNoRole = static_cast<uint8_t>(LoadCellRole::NONE);
} // namespace

TEST_CASE_METHOD(LoadCellTestFixture,
                 "LoadCellManager - SPOOL_WEIGHT is assigned by name or sole cell",
                 "[load_cell][roles]") {
    SECTION("a cell named for a spool holds the role, the other does not") {
        discover_test_sensors();
        SensorEntry spool;
        SensorEntry plain;
        REQUIRE(mgr().find("load_cell spool_weight", spool));
        REQUIRE(mgr().find("load_cell", plain));
        REQUIRE(spool.role == kSpool);
        REQUIRE(plain.role == kNoRole);
        REQUIRE(mgr().has_spool_weight_load_cell());
    }

    SECTION("two cells with no spool name leave the role unheld") {
        discover({"load_cell a", "load_cell b"});
        REQUIRE(mgr().sensor_count() == 2);
        REQUIRE_FALSE(mgr().has_spool_weight_load_cell());
    }

    SECTION("the role is exclusive and not offered") {
        discover({"load_cell spool_a", "load_cell spool_b"});
        SensorEntry a;
        SensorEntry b;
        REQUIRE(mgr().find("load_cell spool_a", a));
        REQUIRE(mgr().find("load_cell spool_b", b));
        REQUIRE(a.role == kSpool);
        REQUIRE(b.role == kNoRole);
        mgr().set_role("load_cell spool_b", kSpool);
        REQUIRE(mgr().find("load_cell spool_a", a));
        REQUIRE(mgr().find("load_cell spool_b", b));
        REQUIRE(a.role == kNoRole);
        REQUIRE(b.role == kSpool);
        REQUIRE(mgr().offered_roles().empty());
    }
}

// A reading belongs to the sensor discovery lists; when the cell vanishes its
// reading goes too, so a later printer's cell of the same name starts empty.
TEST_CASE_METHOD(LoadCellTestFixture,
                 "LoadCellManager - a reconnect without the load cell drops its reading",
                 "[load_cell][state]") {
    discover({"load_cell"});
    update_sensor_state("load_cell", 300.0);
    REQUIRE(ams_state_spool_info().remaining_weight_g == 300.0);

    discover({});
    AmsState::instance().clear_external_spool_info();
    discover({"load_cell"});
    CHECK_FALSE(has_external_spool());
}
