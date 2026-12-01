// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_hh_per_gate_environment.cpp
 * @brief Happy Hare per-gate environment sensors reach each gate's slot.
 *
 * An EMU seals every lane in its own box with its own sensor. Happy Hare v4
 * names them in `mmu_machine.unit_N.environment_sensors`, one per gate
 * (`temperature_sensor Lane_N`); the temperature is that object's, and the
 * humidity is on the chip object of the same name (`aht10 Lane_N`).
 */

#include "ui_ams_slot.h"

#include "../test_helpers/ams_tray_panel_harness.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_happy_hare.h"
#include "ams_state.h"
#include "ams_tray_projection.h"
#include "ams_types.h"
#include "config.h"

#include <cstring>
#include <memory>

#include "../catch_amalgamated.hpp"

namespace {

/// An EMU with a sensor per lane beside a unit whose two gates share one box sensor.
nlohmann::json emu_beside_shared_box() {
    return {
        {"happy_hare_version", "4.0.0"},
        {"num_units", 2},
        {"unit_0",
         {{"name", "EMU"},
          {"num_gates", 2},
          {"environment_sensors",
           nlohmann::json::array({"temperature_sensor Lane_0", "temperature_sensor Lane_1"})}}},
        {"unit_1",
         {{"name", "MMU"}, {"num_gates", 2}, {"environment_sensor", "temperature_sensor box"}}}};
}

nlohmann::json readings() {
    return {{"temperature_sensor Lane_0", {{"temperature", 24.5}}},
            {"aht10 Lane_0", {{"temperature", 24.5}, {"humidity", 31.0}}},
            {"temperature_sensor Lane_1", {{"temperature", 26.0}}},
            {"aht10 Lane_1", {{"temperature", 26.0}, {"humidity", 48.0}}},
            {"temperature_sensor box", {{"temperature", 28.0}}},
            {"aht10 box", {{"temperature", 28.0}, {"humidity", 60.0}}}};
}

} // namespace

TEST_CASE("Happy Hare per-gate sensors fill each gate's own environment",
          "[ams][happy_hare][emu][environment]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates_multi({2, 2});
    helper.test_apply_heater_config(nlohmann::json::object(), emu_beside_shared_box());
    REQUIRE(helper.test_apply_environment_sensor_status(readings()));

    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    const SlotInfo* lane0 = info.get_slot_global(0);
    const SlotInfo* lane1 = info.get_slot_global(1);
    REQUIRE(lane0 != nullptr);
    REQUIRE(lane1 != nullptr);
    REQUIRE(lane0->environment.has_value());
    REQUIRE(lane1->environment.has_value());
    CHECK(lane0->environment->temperature_c == Catch::Approx(24.5f));
    CHECK(lane0->environment->has_humidity);
    CHECK(lane0->environment->humidity_pct == Catch::Approx(31.0f));
    CHECK(lane1->environment->temperature_c == Catch::Approx(26.0f));
    CHECK(lane1->environment->humidity_pct == Catch::Approx(48.0f));

    // The shared box's reading is its unit's, not a lane's.
    for (int gate : {2, 3}) {
        CAPTURE(gate);
        const SlotInfo* slot = info.get_slot_global(gate);
        REQUIRE(slot != nullptr);
        CHECK_FALSE(slot->environment.has_value());
    }
    REQUIRE(info.units[1].environment.has_value());
    CHECK(info.units[1].environment->humidity_pct == Catch::Approx(60.0f));
}

TEST_CASE("Happy Hare per-gate sensor with no reading yet leaves its gate empty",
          "[ams][happy_hare][emu][environment]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates_multi({2, 2});
    helper.test_apply_heater_config(nlohmann::json::object(), emu_beside_shared_box());
    REQUIRE(helper.test_apply_environment_sensor_status(
        {{"temperature_sensor Lane_1", {{"temperature", 26.0}}},
         {"aht10 Lane_1", {{"temperature", 26.0}, {"humidity", 48.0}}}}));

    const auto info = helper.get_system_info();
    const SlotInfo* lane0 = info.get_slot_global(0);
    const SlotInfo* lane1 = info.get_slot_global(1);
    REQUIRE(lane0 != nullptr);
    REQUIRE(lane1 != nullptr);
    CHECK_FALSE(lane0->environment.has_value());
    REQUIRE(lane1->environment.has_value());
    CHECK(lane1->environment->humidity_pct == Catch::Approx(48.0f));
}

// Under the EMU's per-lane lid, each lane's humidity row reads its own sensor.
TEST_CASE_METHOD(helix::test::AmsTrayPanelHarness,
                 "EMU on Happy Hare: each lane's reading comes from its own sensor",
                 "[ams][tray][ui_integration][happy_hare][emu]") {
    // Happy Hare names one sensor per gate; the humidity sits on the chip of the same name.
    struct EmuBackend : AmsBackendHappyHareTestHelper {
        EmuBackend() {
            initialize_test_gates(2);
            system_info_.units[0].name = "EMU";
        }
    };
    auto hh = std::make_unique<EmuBackend>();
    hh->test_apply_heater_config(
        nlohmann::json::object(),
        {{"happy_hare_version", "4.0.0"},
         {"num_units", 1},
         {"unit_0",
          {{"name", "EMU"},
           {"num_gates", 2},
           {"environment_sensors",
            nlohmann::json::array({"temperature_sensor Lane_0", "temperature_sensor Lane_1"})}}}});
    REQUIRE(hh->test_apply_environment_sensor_status(
        {{"temperature_sensor Lane_0", {{"temperature", 24.0}}},
         {"aht10 Lane_0", {{"temperature", 24.0}, {"humidity", 31.0}}},
         {"temperature_sensor Lane_1", {{"temperature", 26.0}}},
         {"aht10 Lane_1", {{"temperature", 26.0}, {"humidity", 58.0}}}}));
    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "3d");
    helix::AmsState::instance().set_backend(std::move(hh));
    build_panel(false);

    REQUIRE(lid_ == helix::ui::tray::LidMode::PerLane);
    const char* expected[] = {"31%", "58%"};
    for (int i = 0; i < 2; ++i) {
        CAPTURE(i);
        lv_obj_t* row = ui_ams_slot_get_lane_humidity(slot(i));
        REQUIRE(row != nullptr);
        lv_obj_t* hum_row = lv_obj_find_by_name(row, "lane_humidity_row");
        REQUIRE(hum_row != nullptr);
        CHECK(std::strcmp(lv_label_get_text(lv_obj_get_child(hum_row, 1)), expected[i]) == 0);
    }
}
