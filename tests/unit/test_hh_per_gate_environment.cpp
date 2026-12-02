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

namespace {
nlohmann::json reading(double temp, double humidity) {
    return {{"temperature", temp}, {"humidity", humidity}};
}
} // namespace

// A sensor a unit names on several gates is one box around them, not each gate's own.
TEST_CASE("Happy Hare sensor named on several gates stays off those gates",
          "[ams][happy_hare][emu][environment]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.test_apply_heater_config(
        nlohmann::json::object(),
        {{"happy_hare_version", "4.0.0"},
         {"num_units", 1},
         {"unit_0",
          {{"name", "EMU"},
           {"num_gates", 4},
           {"environment_sensors",
            nlohmann::json::array({"temperature_sensor box_a", "temperature_sensor box_a",
                                   "temperature_sensor Lane_2", "temperature_sensor Lane_3"})}}}});
    REQUIRE(helper.test_apply_environment_sensor_status(
        {{"temperature_sensor box_a", {{"temperature", 30.0}}},
         {"aht10 box_a", reading(30.0, 20.0)},
         {"temperature_sensor Lane_2", {{"temperature", 25.0}}},
         {"aht10 Lane_2", reading(25.0, 40.0)},
         {"temperature_sensor Lane_3", {{"temperature", 26.0}}},
         {"aht10 Lane_3", reading(26.0, 50.0)}}));

    const auto info = helper.get_system_info();
    CHECK_FALSE(info.get_slot_global(0)->environment.has_value());
    CHECK_FALSE(info.get_slot_global(1)->environment.has_value());
    REQUIRE(info.get_slot_global(2)->environment.has_value());
    CHECK(info.get_slot_global(2)->environment->humidity_pct == Catch::Approx(40.0f));
    REQUIRE(info.get_slot_global(3)->environment.has_value());
    CHECK(info.get_slot_global(3)->environment->humidity_pct == Catch::Approx(50.0f));
}

// A unit whose list is shorter than its gates leaves its last gates bare and does
// not slide the next unit's sensors onto them.
TEST_CASE("Happy Hare short per-gate list does not shift the next unit's gates",
          "[ams][happy_hare][emu][environment]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates_multi({3, 2});
    helper.test_apply_heater_config(
        nlohmann::json::object(),
        {{"happy_hare_version", "4.0.0"},
         {"num_units", 2},
         {"unit_0",
          {{"name", "EMU"},
           {"num_gates", 3},
           {"environment_sensors",
            nlohmann::json::array({"temperature_sensor Lane_0", "temperature_sensor Lane_1"})}}},
         {"unit_1",
          {{"name", "EMU2"},
           {"num_gates", 2},
           {"environment_sensors",
            nlohmann::json::array({"temperature_sensor Lane_3", "temperature_sensor Lane_4"})}}}});
    REQUIRE(helper.test_apply_environment_sensor_status({{"aht10 Lane_0", reading(24.0, 10.0)},
                                                         {"aht10 Lane_1", reading(24.0, 11.0)},
                                                         {"aht10 Lane_3", reading(24.0, 13.0)},
                                                         {"aht10 Lane_4", reading(24.0, 14.0)}}));

    helper.test_parse_mmu_state({{"gate", 3}});
    const auto info = helper.get_system_info();
    CHECK_FALSE(info.get_slot_global(2)->environment.has_value());
    REQUIRE(info.get_slot_global(3)->environment.has_value());
    CHECK(info.get_slot_global(3)->environment->humidity_pct == Catch::Approx(13.0f));
    // The unit's chip reads its active lane.
    REQUIRE(info.units[1].environment.has_value());
    CHECK(info.units[1].environment->humidity_pct == Catch::Approx(13.0f));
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

// An EMU's unit chip reads the lane feeding from it, then the lane last used.
TEST_CASE("Happy Hare EMU unit climate follows the active, then the last used, lane",
          "[ams][happy_hare][emu][environment]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates_multi({2, 2});
    helper.test_apply_heater_config(nlohmann::json::object(), emu_beside_shared_box());

    SECTION("nothing selected yet shows no reading") {
        REQUIRE(helper.test_apply_environment_sensor_status(readings()));
        CHECK_FALSE(helper.get_system_info().units[0].environment.has_value());
    }

    SECTION("the active lane, then the new lane after a switch") {
        REQUIRE(helper.test_apply_environment_sensor_status(readings()));
        helper.test_parse_mmu_state({{"gate", 1}});
        auto info = helper.get_system_info();
        REQUIRE(info.units[0].environment.has_value());
        CHECK(info.units[0].environment->humidity_pct == Catch::Approx(48.0f));

        helper.test_parse_mmu_state({{"gate", 0}});
        info = helper.get_system_info();
        REQUIRE(info.units[0].environment.has_value());
        CHECK(info.units[0].environment->humidity_pct == Catch::Approx(31.0f));
    }

    SECTION("after an unload the last used lane stays") {
        REQUIRE(helper.test_apply_environment_sensor_status(readings()));
        helper.test_parse_mmu_state({{"gate", 1}});
        helper.test_parse_mmu_state({{"gate", -1}});
        const auto info = helper.get_system_info();
        REQUIRE(info.units[0].environment.has_value());
        CHECK(info.units[0].environment->humidity_pct == Catch::Approx(48.0f));
    }

    SECTION("a lane in the other unit leaves this unit on its last used lane") {
        REQUIRE(helper.test_apply_environment_sensor_status(readings()));
        helper.test_parse_mmu_state({{"gate", 0}});
        helper.test_parse_mmu_state({{"gate", 2}});
        const auto info = helper.get_system_info();
        REQUIRE(info.units[0].environment.has_value());
        CHECK(info.units[0].environment->humidity_pct == Catch::Approx(31.0f));
        REQUIRE(info.units[1].environment.has_value());
        CHECK(info.units[1].environment->humidity_pct == Catch::Approx(60.0f));
    }
}
