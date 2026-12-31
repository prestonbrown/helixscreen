// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_fan_char.cpp
 * @brief Characterization tests for PrinterState fan domain
 *
 * These tests capture the CURRENT behavior of fan-related subjects
 * in PrinterState before extraction to a dedicated PrinterFanState class.
 *
 * Static subjects (2 total):
 * - fan_speed_ (int, 0-100% - main part cooling fan speed)
 * - fans_version_ (int, incremented on fan list changes)
 *
 * Dynamic subjects (per-fan):
 * - fan_speed_subjects_[name] (int, 0-100% for each discovered fan)
 *
 * JSON format: {"fan": {"speed": 0.75}} or {"heater_fan hotend_fan": {"speed": 0.5}}
 * - Values are 0.0-1.0 floats, converted to 0-100% integers
 *
 * Fan types:
 * - "fan" -> PART_COOLING (controllable)
 * - "heater_fan *" -> HEATER_FAN (not controllable)
 * - "controller_fan *" -> CONTROLLER_FAN (not controllable)
 * - "fan_generic *" -> GENERIC_FAN (controllable)
 */

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "printer_fan_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;
using helix::FanType;

// ============================================================================
// Initial State Tests - Document default initialization behavior
// ============================================================================

TEST_CASE("Fan characterization: initial values after init", "[characterization][fan][init]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    SECTION("no per-fan subjects initially") {
        // Before init_fans(), no per-fan subjects exist
        REQUIRE(state.fan_state().get_fan_speed_subject("fan") == nullptr);
        REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan") == nullptr);
    }

    SECTION("fans vector is empty initially") {
        REQUIRE(state.fan_state().get_fans().empty());
    }
}

// ============================================================================
// init_fans() Tests - Fan discovery and per-fan subject creation
// ============================================================================

TEST_CASE("Fan characterization: init_fans creates per-fan subjects",
          "[characterization][fan][init_fans]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan", "fan_generic aux_fan"});

    SECTION("per-fan subjects created for each fan") {
        REQUIRE(state.fan_state().get_fan_speed_subject("fan") != nullptr);
        REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan") != nullptr);
        REQUIRE(state.fan_state().get_fan_speed_subject("fan_generic aux_fan") != nullptr);
    }

    SECTION("unknown fan returns nullptr") {
        REQUIRE(state.fan_state().get_fan_speed_subject("nonexistent") == nullptr);
        REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan other_fan") == nullptr);
    }

    SECTION("fans_version increments on init_fans") {
        int initial_version = lv_subject_get_int(state.fan_state().get_fans_version_subject());
        // First init_fans already bumped it, so initial_version should be 1
        REQUIRE(initial_version == 1);
    }
}

TEST_CASE("Fan characterization: init_fans populates fans vector",
          "[characterization][fan][init_fans]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "controller_fan mcu_fan", "fan_generic aux"});

    SECTION("fans vector has correct size") {
        REQUIRE(state.fan_state().get_fans().size() == 4);
    }

    SECTION("FanInfo object_name matches input") {
        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].object_name == "fan");
        REQUIRE(fans[1].object_name == "heater_fan hotend_fan");
        REQUIRE(fans[2].object_name == "controller_fan mcu_fan");
        REQUIRE(fans[3].object_name == "fan_generic aux");
    }

    SECTION("FanInfo speed_percent initializes to 0") {
        const auto& fans = state.fan_state().get_fans();
        for (const auto& fan : fans) {
            REQUIRE(fan.speed_percent == 0);
        }
    }
}

// ============================================================================
// Fan Type Classification Tests - Verify type determination from object name
// ============================================================================

TEST_CASE("Fan characterization: fan type classification", "[characterization][fan][type]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "controller_fan mcu_fan", "fan_generic aux"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("\"fan\" is PART_COOLING type") {
        REQUIRE(fans[0].type == FanType::PART_COOLING);
    }

    SECTION("\"heater_fan *\" is HEATER_FAN type") {
        REQUIRE(fans[1].type == FanType::HEATER_FAN);
    }

    SECTION("\"controller_fan *\" is CONTROLLER_FAN type") {
        REQUIRE(fans[2].type == FanType::CONTROLLER_FAN);
    }

    SECTION("\"fan_generic *\" is GENERIC_FAN type") {
        REQUIRE(fans[3].type == FanType::GENERIC_FAN);
    }
}

TEST_CASE("Fan characterization: fan controllability", "[characterization][fan][controllable]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "controller_fan mcu_fan", "fan_generic aux"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("PART_COOLING is controllable") {
        REQUIRE(fans[0].is_controllable == true);
    }

    SECTION("HEATER_FAN is not controllable") {
        REQUIRE(fans[1].is_controllable == false);
    }

    SECTION("CONTROLLER_FAN is not controllable") {
        REQUIRE(fans[2].is_controllable == false);
    }

    SECTION("GENERIC_FAN is controllable") {
        REQUIRE(fans[3].is_controllable == true);
    }
}

// ============================================================================
// Fan Speed Update Tests - JSON parsing and subject updates
// ============================================================================

TEST_CASE("Fan characterization: main fan speed updates from JSON",
          "[characterization][fan][update]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Must init fans for multi-fan tracking to work
    state.fan_state().init_fans({"fan"});

    SECTION("full speed (1.0 -> 100%)") {
        json status = {{"fan", {{"speed", 1.0}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 100);
    }

    SECTION("half speed (0.5 -> 50%)") {
        json status = {{"fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 50);
    }

    SECTION("off (0.0 -> 0%)") {
        // First turn on
        json on_status = {{"fan", {{"speed", 1.0}}}};
        state.update_from_status(on_status);
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 100);

        // Then turn off
        json off_status = {{"fan", {{"speed", 0.0}}}};
        state.update_from_status(off_status);
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 0);
    }

    SECTION("75% speed (0.75 -> 75%)") {
        json status = {{"fan", {{"speed", 0.75}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 75);
    }

    SECTION("25% speed (0.25 -> 25%)") {
        json status = {{"fan", {{"speed", 0.25}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 25);
    }
}

TEST_CASE("Main fan speed returns to the bare fan when the active tool names no fan",
          "[fan][fan_state][tool_state]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& fans = state.fan_state();
    fans.init_fans({"fan", "fan_generic T1_part_fan"});
    // Both fans steady: a differential feed reports neither again.
    state.update_from_status(
        {{"fan", {{"speed", 0.3}}}, {"fan_generic T1_part_fan", {{"speed", 0.8}}}});
    REQUIRE(lv_subject_get_int(fans.get_fan_speed_subject()) == 30);

    fans.set_active_tool_fans("extruder1", "T1_part_fan");
    REQUIRE(lv_subject_get_int(fans.get_fan_speed_subject()) == 80);

    // T0 names no fan of its own, so the main speed reads the bare [fan] again.
    fans.set_active_tool_fans("extruder", "");
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 30);

    fans.set_active_tool_fans("", "");
    fans.init_fans({});
}

TEST_CASE("Main fan speed ignores the bare fan while the active tool has its own part fan",
          "[fan][fan_state][tool_state]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& fans = state.fan_state();
    fans.init_fans({"fan", "fan_generic T1_part_fan"});
    fans.set_active_tool_fans("extruder1", "T1_part_fan");

    SECTION("bare fan reported after the tool fan") {
        state.update_from_status({{"fan_generic T1_part_fan", {{"speed", 0.8}}}});
        state.update_from_status({{"fan", {{"speed", 0.2}}}});
    }
    SECTION("bare fan reported before the tool fan") {
        state.update_from_status({{"fan", {{"speed", 0.2}}}});
        state.update_from_status({{"fan_generic T1_part_fan", {{"speed", 0.8}}}});
    }
    SECTION("both in one frame") {
        state.update_from_status(
            {{"fan", {{"speed", 0.2}}}, {"fan_generic T1_part_fan", {{"speed", 0.8}}}});
    }

    // The bare fan's reading arrived; only the main speed leaves it out.
    REQUIRE(lv_subject_get_int(fans.get_fan_speed_subject("fan")) == 20);
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 80);

    fans.set_active_tool_fans("", "");
    fans.init_fans({});
}

TEST_CASE("Main fan speed follows the active tool's part fan over the configured one",
          "[fan][fan_state][tool_state]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& fans = state.fan_state();

    // The wizard left the part role on T0's fan; T1 is mounted. fan_generic
    // fans report "speed", output_pin fans report "value".
    struct Kind {
        const char* t0;
        const char* t1;
        const char* field;
    };
    const Kind kind = GENERATE(Kind{"fan_generic T0_part_fan", "fan_generic T1_part_fan", "speed"},
                               Kind{"output_pin fan0", "output_pin fan1", "value"});
    CAPTURE(kind.t1);
    FanRoleConfig roles;
    roles.part_fan = kind.t0;
    fans.init_fans({kind.t0, kind.t1}, roles);
    fans.set_active_tool_fans("extruder1", kind.t1);

    state.update_from_status({{kind.t1, {{kind.field, 0.6}}}});
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 60);

    state.update_from_status({{kind.t0, {{kind.field, 0.3}}}});
    REQUIRE(lv_subject_get_int(fans.get_fan_speed_subject(kind.t0)) == 30);
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 60);

    fans.set_active_tool_fans("", "");
    fans.init_fans({});
}

// A printer switch deinits the subjects and rebuilds the UI, and the UI built
// then asks for the primary fans before the next printer's discovery runs.
TEST_CASE("After a printer switch the primary fans name none of the previous printer's",
          "[fan][fan_state][printer_switch]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& fans = state.fan_state();

    // A toolchanger with T2 mounted.
    FanRoleConfig toolchanger;
    toolchanger.part_fan = "fan_generic T0_partfan";
    toolchanger.hotend_fan = "heater_fan hotend_fan0";
    toolchanger.aux_fan = "fan_generic BedFans";
    fans.init_fans({"fan_generic BedFans", "fan_generic T0_partfan", "heater_fan hotend_fan0",
                    "fan_generic T2_partfan", "heater_fan hotend_fan2"},
                   toolchanger);
    fans.set_heater_fans(
        {{"heater_fan hotend_fan0", {"extruder"}}, {"heater_fan hotend_fan2", {"extruder2"}}});
    fans.set_active_tool_fans("extruder2", "T2_partfan");
    REQUIRE(fans.classify_primary_fans().part == "fan_generic T2_partfan");
    REQUIRE(fans.classify_primary_fans().hotend == "heater_fan hotend_fan2");

    state.deinit_subjects();
    state.init_subjects(false);

    const PrimaryFans before_discovery = fans.classify_primary_fans();
    CHECK(before_discovery.part.empty());
    CHECK(before_discovery.hotend.empty());
    CHECK(before_discovery.aux.empty());
    CHECK(fans.get_fans().empty());

    FanRoleConfig single;
    single.part_fan = "fan";
    single.hotend_fan = "heater_fan power_fan";
    fans.init_fans({"fan", "heater_fan power_fan", "fan_generic cavity_fan"}, single);
    const PrimaryFans after_discovery = fans.classify_primary_fans();
    CHECK(after_discovery.part == "fan");
    CHECK(after_discovery.hotend == "heater_fan power_fan");
    CHECK(after_discovery.aux == "fan_generic cavity_fan");

    fans.init_fans({});
}

TEST_CASE("Fan characterization: per-fan speed updates from JSON",
          "[characterization][fan][update][per-fan]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan", "fan_generic aux"});

    SECTION("main fan update affects per-fan subject") {
        json status = {{"fan", {{"speed", 0.8}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 80);
    }

    SECTION("heater_fan update affects its per-fan subject") {
        json status = {{"heater_fan hotend_fan", {{"speed", 0.6}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 60);
    }

    SECTION("fan_generic update affects its per-fan subject") {
        json status = {{"fan_generic aux", {{"speed", 0.4}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan_generic aux")) ==
                40);
    }

    SECTION("updates for different fans are independent") {
        json status1 = {{"fan", {{"speed", 0.9}}}};
        state.update_from_status(status1);

        json status2 = {{"heater_fan hotend_fan", {{"speed", 0.3}}}};
        state.update_from_status(status2);

        // Both should retain their values
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 90);
        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 30);
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan_generic aux")) ==
                0);
    }
}

// ============================================================================
// max_power normalization — Klipper reports `speed` scaled by the fan's
// configured max_power (last_fan_value = value * max_power). Divide it back out
// so a fan running full-on reads 100%, matching Mainsail. (heater-fan 50% bug)
// ============================================================================

TEST_CASE("Fan max_power normalization", "[fan][update][max_power]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    SECTION("heater_fan full-on with max_power 0.5 reads 100%") {
        // Klipper reports speed=0.5 for a fan configured max_power: 0.5 running
        // at logical full. Without normalization HelixScreen showed 50%.
        state.fan_state().init_fans({"heater_fan hotend_fan"}, {},
                                    {{"heater_fan hotend_fan", 0.5}});
        json status = {{"heater_fan hotend_fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 100);
    }

    SECTION("no max_power configured leaves speed unchanged (default 1.0)") {
        state.fan_state().init_fans({"heater_fan hotend_fan"});
        json status = {{"heater_fan hotend_fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 50);
    }

    SECTION("part fan normalization drives the main fan_speed_ subject") {
        // Part fan with max_power 0.8: a logical 50% request stores 0.4; dividing
        // back out yields 50% on the hero slider subject.
        state.fan_state().init_fans({"fan"}, {}, {{"fan", 0.8}});
        json status = {{"fan", {{"speed", 0.4}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 50);
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 50);
    }

    SECTION("normalized result clamps to 100%") {
        // Defensive: even if a report exceeds max_power, don't overshoot 100.
        state.fan_state().init_fans({"heater_fan hotend_fan"}, {},
                                    {{"heater_fan hotend_fan", 0.5}});
        json status = {{"heater_fan hotend_fan", {{"speed", 0.6}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 100);
    }
}

TEST_CASE("Fan characterization: FanInfo speed_percent updates",
          "[characterization][fan][update][faninfo]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"});

    SECTION("FanInfo speed_percent updates with JSON") {
        json status = {{"fan", {{"speed", 0.65}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 65);
    }

    SECTION("FanInfo speed_percent updates for heater_fan") {
        json status = {{"heater_fan hotend_fan", {{"speed", 0.45}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[1].speed_percent == 45);
    }
}

// ============================================================================
// Observer Notification Tests - Verify observers fire on fan changes
// ============================================================================

TEST_CASE("Fan characterization: observer fires when fan_speed changes",
          "[characterization][fan][observer]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"fan"});

    auto observer_cb = [](lv_observer_t* observer, lv_subject_t* subject) {
        int* count_ptr = static_cast<int*>(lv_observer_get_user_data(observer));
        int* value_ptr = count_ptr + 1;

        (*count_ptr)++;
        *value_ptr = lv_subject_get_int(subject);
    };

    int user_data[2] = {0, -1}; // [callback_count, last_value]

    lv_observer_t* observer =
        lv_subject_add_observer(state.fan_state().get_fan_speed_subject(), observer_cb, user_data);

    // LVGL auto-notifies observers when first added
    REQUIRE(user_data[0] == 1);
    REQUIRE(user_data[1] == 0); // Initial value is 0

    // Update fan speed
    json status = {{"fan", {{"speed", 0.75}}}};
    state.update_from_status(status);

    REQUIRE(user_data[0] >= 2); // At least one more notification
    REQUIRE(user_data[1] == 75);

    lv_observer_remove(observer);
}

TEST_CASE("Fan characterization: observer fires on per-fan subject change",
          "[characterization][fan][observer][per-fan]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"heater_fan hotend_fan"});

    auto observer_cb = [](lv_observer_t* observer, lv_subject_t* subject) {
        int* count_ptr = static_cast<int*>(lv_observer_get_user_data(observer));
        int* value_ptr = count_ptr + 1;

        (*count_ptr)++;
        *value_ptr = lv_subject_get_int(subject);
    };

    int user_data[2] = {0, -1};

    lv_subject_t* per_fan_subject =
        state.fan_state().get_fan_speed_subject("heater_fan hotend_fan");
    REQUIRE(per_fan_subject != nullptr);

    lv_observer_t* observer = lv_subject_add_observer(per_fan_subject, observer_cb, user_data);

    // Initial notification on add
    REQUIRE(user_data[0] == 1);
    REQUIRE(user_data[1] == 0);

    // Update fan speed
    json status = {{"heater_fan hotend_fan", {{"speed", 0.5}}}};
    state.update_from_status(status);

    REQUIRE(user_data[0] >= 2);
    REQUIRE(user_data[1] == 50);

    lv_observer_remove(observer);
}

TEST_CASE("Fan characterization: fans_version observer fires on init_fans",
          "[characterization][fan][observer][version]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto observer_cb = [](lv_observer_t* observer, lv_subject_t* subject) {
        int* count_ptr = static_cast<int*>(lv_observer_get_user_data(observer));
        int* value_ptr = count_ptr + 1;

        (*count_ptr)++;
        *value_ptr = lv_subject_get_int(subject);
    };

    int user_data[2] = {0, -1};

    lv_observer_t* observer = lv_subject_add_observer(state.fan_state().get_fans_version_subject(),
                                                      observer_cb, user_data);

    // Initial notification
    REQUIRE(user_data[0] == 1);
    REQUIRE(user_data[1] == 0);

    // init_fans should bump version
    state.fan_state().init_fans({"fan"});

    REQUIRE(user_data[0] >= 2);
    REQUIRE(user_data[1] == 1);

    // Calling init_fans again should bump version again
    state.fan_state().init_fans({"fan", "heater_fan hotend"});

    REQUIRE(user_data[0] >= 3);
    REQUIRE(user_data[1] == 2);

    lv_observer_remove(observer);
}

// ============================================================================
// Update Ignored Tests - Updates without init_fans or for unknown fans
// ============================================================================

TEST_CASE("Fan characterization: updates before init_fans", "[characterization][fan][no_init]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Do NOT call init_fans

    SECTION("main fan subject still updates (static subject)") {
        json status = {{"fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        // The static fan_speed_ subject should still update
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 50);
    }

    SECTION("per-fan subject returns nullptr without init_fans") {
        // Without init_fans, no per-fan subjects exist
        REQUIRE(state.fan_state().get_fan_speed_subject("fan") == nullptr);
    }
}

TEST_CASE("Fan characterization: update for undiscovered fan is ignored",
          "[characterization][fan][unknown]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Only init some fans
    state.fan_state().init_fans({"fan"});

    SECTION("update for unknown heater_fan does not create subject") {
        json status = {{"heater_fan hotend_fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        // Should not create a subject for unknown fan
        REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan") == nullptr);
    }

    SECTION("known fan still updates correctly") {
        json status = {{"fan", {{"speed", 0.75}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 75);
    }
}

// ============================================================================
// Reset Cycle Tests - Verify behavior across reset_for_testing cycles
// ============================================================================

TEST_CASE("Fan characterization: per-fan subjects cleared on reset",
          "[characterization][fan][reset]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"});

    // Verify subjects exist
    REQUIRE(state.fan_state().get_fan_speed_subject("fan") != nullptr);
    REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan") != nullptr);

    // Update values
    json status = {{"fan", {{"speed", 0.8}}}};
    state.update_from_status(status);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 80);

    // Reset
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Per-fan subjects should be cleared
    REQUIRE(state.fan_state().get_fan_speed_subject("fan") == nullptr);
    REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan") == nullptr);

    // fans_ is cleared too. It used to survive reset() — the characterization
    // note here called that out and left the refactor for later. It stopped being
    // cosmetic once init_fans() began carrying speed_percent/ever_ran/rpm across a
    // re-init (#1181): a surviving fans_ leaks live readings into the next test.
    REQUIRE(state.fan_state().get_fans().empty());
}

TEST_CASE("Fan characterization: static subjects reset to defaults",
          "[characterization][fan][reset]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan"});

    // Set values
    json status = {{"fan", {{"speed", 0.75}}}};
    state.update_from_status(status);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 75);

    int version_before = lv_subject_get_int(state.fan_state().get_fans_version_subject());
    REQUIRE(version_before == 1);

    // Reset
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Static subjects should be back to defaults
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 0);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fans_version_subject()) == 0);
}

TEST_CASE("Fan characterization: reinitializing fans replaces previous subjects",
          "[characterization][fan][reinit]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // First init
    state.fan_state().init_fans({"fan"});
    lv_subject_t* fan_subject_v1 = state.fan_state().get_fan_speed_subject("fan");
    REQUIRE(fan_subject_v1 != nullptr);

    json status = {{"fan", {{"speed", 0.5}}}};
    state.update_from_status(status);
    REQUIRE(lv_subject_get_int(fan_subject_v1) == 50);

    // Reinit with different fans
    state.fan_state().init_fans({"heater_fan hotend_fan"});

    // Old fan subject should be gone
    REQUIRE(state.fan_state().get_fan_speed_subject("fan") == nullptr);

    // New fan subject should exist
    REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan") != nullptr);

    // fans_version should have incremented
    REQUIRE(lv_subject_get_int(state.fan_state().get_fans_version_subject()) == 2);
}

// ============================================================================
// Independence Tests - Verify fan updates don't affect other subjects
// ============================================================================

TEST_CASE("Fan characterization: fan update does not affect non-fan subjects",
          "[characterization][fan][independence]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"fan"});

    // Set some non-fan values first
    json initial = {{"toolhead", {{"position", {100.0, 200.0, 30.0}}}}};
    state.update_from_status(initial);

    REQUIRE(lv_subject_get_int(state.motion_state().get_position_x_subject()) == 10000); // centimm

    // Now update fan
    json fan_update = {{"fan", {{"speed", 0.75}}}};
    state.update_from_status(fan_update);

    // Fan value should be updated
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 75);

    // Position should be unchanged (in centimm)
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_x_subject()) == 10000);
}

TEST_CASE("Fan characterization: non-fan update does not affect fan subjects",
          "[characterization][fan][independence]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"fan"});

    // Set fan value first
    json fan_status = {{"fan", {{"speed", 0.8}}}};
    state.update_from_status(fan_status);

    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 80);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 80);

    // Now update position (non-fan)
    json position_update = {{"toolhead", {{"position", {50.0, 75.0, 10.0}}}}};
    state.update_from_status(position_update);

    // Fan values should be unchanged
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 80);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 80);
}

// ============================================================================
// Multiple Observer Tests - Verify observer isolation and independence
// ============================================================================

TEST_CASE("Fan characterization: observers on different fan subjects are independent",
          "[characterization][fan][observer][independence]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"});

    int main_count = 0;
    int per_fan_count = 0;

    auto observer_cb = [](lv_observer_t* observer, lv_subject_t*) {
        int* count = static_cast<int*>(lv_observer_get_user_data(observer));
        (*count)++;
    };

    lv_observer_t* main_observer = lv_subject_add_observer(
        state.fan_state().get_fan_speed_subject(), observer_cb, &main_count);
    lv_observer_t* per_fan_observer = lv_subject_add_observer(
        state.fan_state().get_fan_speed_subject("fan"), observer_cb, &per_fan_count);

    // Both observers fire on initial add
    REQUIRE(main_count == 1);
    REQUIRE(per_fan_count == 1);

    // Update main fan
    json status = {{"fan", {{"speed", 0.5}}}};
    state.update_from_status(status);

    // Both should have received notifications (main fan update affects both subjects)
    REQUIRE(main_count >= 2);
    REQUIRE(per_fan_count >= 2);

    lv_observer_remove(main_observer);
    lv_observer_remove(per_fan_observer);
}

TEST_CASE("Fan characterization: multiple observers on same fan subject all fire",
          "[characterization][fan][observer]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"fan"});

    int count1 = 0, count2 = 0, count3 = 0;

    auto observer_cb = [](lv_observer_t* observer, lv_subject_t*) {
        int* count = static_cast<int*>(lv_observer_get_user_data(observer));
        (*count)++;
    };

    lv_observer_t* observer1 =
        lv_subject_add_observer(state.fan_state().get_fan_speed_subject(), observer_cb, &count1);
    lv_observer_t* observer2 =
        lv_subject_add_observer(state.fan_state().get_fan_speed_subject(), observer_cb, &count2);
    lv_observer_t* observer3 =
        lv_subject_add_observer(state.fan_state().get_fan_speed_subject(), observer_cb, &count3);

    // All observers fire on initial add
    REQUIRE(count1 == 1);
    REQUIRE(count2 == 1);
    REQUIRE(count3 == 1);

    // Single update should fire all three
    json status = {{"fan", {{"speed", 0.5}}}};
    state.update_from_status(status);

    REQUIRE(count1 >= 2);
    REQUIRE(count2 >= 2);
    REQUIRE(count3 >= 2);

    lv_observer_remove(observer1);
    lv_observer_remove(observer2);
    lv_observer_remove(observer3);
}

// ============================================================================
// Edge Cases - Boundary values and unusual inputs
// ============================================================================

TEST_CASE("Fan characterization: edge cases and boundary values", "[characterization][fan][edge]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.fan_state().init_fans({"fan"});

    SECTION("very small speed values") {
        json status = {{"fan", {{"speed", 0.01}}}};
        state.update_from_status(status);

        // 0.01 * 100 = 1%
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 1);
    }

    SECTION("speed value exactly 0.5") {
        json status = {{"fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 50);
    }

    SECTION("speed value exactly 1.0") {
        json status = {{"fan", {{"speed", 1.0}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 100);
    }

    SECTION("speed value slightly above 1.0 (clamping behavior)") {
        json status = {{"fan", {{"speed", 1.01}}}};
        state.update_from_status(status);

        // Depends on implementation - typically clamped to 100
        int speed = lv_subject_get_int(state.fan_state().get_fan_speed_subject());
        REQUIRE(speed <= 101); // Allow for 101 if not clamped
    }

    SECTION("missing speed field is handled gracefully") {
        json status = {{"fan", {{"rpm", 5000}}}};
        state.update_from_status(status);

        // Value should remain at initial 0 (no crash)
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 0);
    }

    SECTION("non-number speed field is handled gracefully") {
        json status = {{"fan", {{"speed", "fast"}}}};
        state.update_from_status(status);

        // Value should remain at initial 0 (no crash)
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 0);
    }
}

TEST_CASE("Fan characterization: empty init_fans", "[characterization][fan][edge]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    SECTION("init_fans with empty vector") {
        state.fan_state().init_fans({});

        REQUIRE(state.fan_state().get_fans().empty());
        // Version should still increment
        REQUIRE(lv_subject_get_int(state.fan_state().get_fans_version_subject()) == 1);
    }
}

TEST_CASE("Fan characterization: fan with unusual name format", "[characterization][fan][edge]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    SECTION("fan_generic with underscore in name") {
        state.fan_state().init_fans({"fan_generic aux_cooling_fan"});

        REQUIRE(state.fan_state().get_fan_speed_subject("fan_generic aux_cooling_fan") != nullptr);
        REQUIRE(state.fan_state().get_fans()[0].type == FanType::GENERIC_FAN);
        REQUIRE(state.fan_state().get_fans()[0].is_controllable == true);
    }

    SECTION("heater_fan with multiple words") {
        state.fan_state().init_fans({"heater_fan my_custom_hotend_fan"});

        REQUIRE(state.fan_state().get_fan_speed_subject("heater_fan my_custom_hotend_fan") !=
                nullptr);
        REQUIRE(state.fan_state().get_fans()[0].type == FanType::HEATER_FAN);
        REQUIRE(state.fan_state().get_fans()[0].is_controllable == false);
    }

    SECTION("heater_fan_throttled is a heater fan") {
        state.fan_state().init_fans({"heater_fan_throttled chamber_heat_fan"});

        REQUIRE(state.fan_state().get_fans()[0].type == FanType::HEATER_FAN);
        REQUIRE(state.fan_state().get_fans()[0].is_controllable == false);
        CHECK(state.fan_state().get_fans()[0].display_name == "Chamber Heat Fan");
    }
}

// ============================================================================
// Init Ordering Tests - Verify init_fans must precede update_from_status
// ============================================================================

TEST_CASE("Fan characterization: init_fans before update populates per-fan speeds",
          "[characterization][fan][ordering]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Correct order: init fans FIRST, then send status updates
    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"});

    json status = {{"fan", {{"speed", 0.75}}}, {"heater_fan hotend_fan", {{"speed", 0.6}}}};
    state.update_from_status(status);

    SECTION("per-fan subjects reflect updated speeds") {
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 75);
        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 60);
    }

    SECTION("FanInfo speed_percent reflects updated speeds") {
        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 75);
        REQUIRE(fans[1].speed_percent == 60);
    }
}

TEST_CASE("Fan characterization: update before init_fans drops per-fan speeds",
          "[characterization][fan][ordering]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Wrong order: send status updates BEFORE init_fans
    json status = {{"fan", {{"speed", 0.75}}}, {"heater_fan hotend_fan", {{"speed", 0.6}}}};
    state.update_from_status(status);

    // Now init fans (after updates were already sent)
    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"});

    SECTION("per-fan subjects are at 0 — updates were dropped") {
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 0);
        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) == 0);
    }

    SECTION("FanInfo speed_percent is 0 — updates were dropped") {
        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 0);
        REQUIRE(fans[1].speed_percent == 0);
    }

    SECTION("static fan_speed subject was updated despite wrong order") {
        // The static fan_speed_ subject updates regardless of init_fans,
        // but init_fans resets it to 0 when creating subjects
        // After init_fans, subsequent updates will work
        json new_status = {{"fan", {{"speed", 0.5}}}};
        state.update_from_status(new_status);
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 50);
    }
}

// ============================================================================
// FanRoleConfig Tests - Configured fan role classification and naming
// ============================================================================

TEST_CASE("Fan role config: configured part fan classified as PART_COOLING", "[fan][role_config]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic Fanm106";

    // bare "fan" is skipped when a different fan is configured as part cooling
    state.fan_state().init_fans(
        {"fan", "fan_generic Fanm106", "heater_fan heat_fan", "fan_generic chamber_fan"}, roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("bare 'fan' is skipped — only 3 fans registered") {
        REQUIRE(fans.size() == 3);
    }

    SECTION("configured part fan is classified as PART_COOLING") {
        REQUIRE(fans[0].type == helix::FanType::PART_COOLING);
        REQUIRE(fans[0].is_controllable == true);
    }

    SECTION("other fans retain normal classification") {
        REQUIRE(fans[1].type == helix::FanType::HEATER_FAN);
        REQUIRE(fans[2].type == helix::FanType::GENERIC_FAN);
    }
}

TEST_CASE("Fan role config: display name overrides from configured roles",
          "[fan][role_config][display_name]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic Fanm106";
    roles.hotend_fan = "heater_fan heat_fan";
    roles.chamber_fan = "fan_generic chamber_fan";
    roles.exhaust_fan = "fan_generic external_fan";

    // bare "fan" is skipped when a different fan is configured as part cooling
    state.fan_state().init_fans({"fan", "fan_generic Fanm106", "heater_fan heat_fan",
                                 "fan_generic chamber_fan", "fan_generic external_fan",
                                 "controller_fan driver_fan"},
                                roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("bare 'fan' is skipped — only 5 fans registered") {
        REQUIRE(fans.size() == 5);
    }

    SECTION("configured part fan gets 'Part Fan' display name") {
        REQUIRE(fans[0].display_name == "Part Fan");
    }

    SECTION("configured hotend fan gets 'Hotend Fan' display name") {
        REQUIRE(fans[1].display_name == "Hotend Fan");
    }

    SECTION("configured chamber fan gets 'Chamber Fan' display name") {
        REQUIRE(fans[2].display_name == "Chamber Fan");
    }

    SECTION("configured exhaust fan gets 'Exhaust Fan' display name") {
        REQUIRE(fans[3].display_name == "Exhaust Fan");
    }

    SECTION("unconfigured fan uses auto-generated display name") {
        // "controller_fan driver_fan" not in any role config -> auto-generated
        REQUIRE(fans[4].display_name == "Driver Fan");
    }

    // The QIDI Q2: its exhaust fan is found first, and runs with the aux fan while the part
    // fan is idle.
    roles.aux_fan = "fan_generic side_fan";
    state.fan_state().init_fans({roles.exhaust_fan, roles.part_fan, roles.aux_fan}, roles);
    state.update_from_status(
        {{roles.exhaust_fan, {{"speed", 0.5}}}, {roles.aux_fan, {{"speed", 0.5}}}});
    CHECK(state.fan_state().classify_primary_fans().part == roles.part_fan);
    CHECK(state.fan_state().classify_primary_fans().aux == roles.aux_fan);
}

TEST_CASE(
    "Fan role config: a role name another fan already shows also names the role fan's hardware",
    "[fan][role_config][display_name]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // The exhaust role sits on bento_mini while a fan named exhaust_fan has no role (#2245).
    helix::FanRoleConfig roles;
    roles.exhaust_fan = "fan_generic bento_mini";
    state.fan_state().init_fans({"fan_generic exhaust_fan", "fan_generic bento_mini"}, roles);

    auto name_of = [&](const std::string& object) {
        for (const auto& fan : state.fan_state().get_fans()) {
            if (fan.object_name == object) {
                return fan.display_name;
            }
        }
        return std::string("<missing>");
    };

    CHECK(name_of("fan_generic exhaust_fan") == "Exhaust Fan");
    CHECK(name_of("fan_generic bento_mini") == "Exhaust Fan (Bento Mini Fan)");

    SECTION("renaming the other fan gives the role fan its plain role name back") {
        state.fan_state().rename_fan("fan_generic exhaust_fan", "Rear Exhaust");
        CHECK(name_of("fan_generic exhaust_fan") == "Rear Exhaust");
        CHECK(name_of("fan_generic bento_mini") == "Exhaust Fan");
        state.fan_state().rename_fan("fan_generic exhaust_fan", "");
        CHECK(name_of("fan_generic bento_mini") == "Exhaust Fan (Bento Mini Fan)");
    }
}

TEST_CASE("Fan role config: a role fan is compared with the name the other fan actually shows",
          "[fan][role_config][display_name]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto name_of = [&](const std::string& object) {
        for (const auto& fan : state.fan_state().get_fans()) {
            if (fan.object_name == object) {
                return fan.display_name;
            }
        }
        return std::string("<missing>");
    };

    SECTION("an unassigned chamber_fan shows its refined name, which no role label matches") {
        helix::FanRoleConfig roles;
        roles.chamber_fan = "fan_generic nevermore";
        state.fan_state().init_fans({"temperature_fan chamber_fan", "fan_generic nevermore"},
                                    roles);
        REQUIRE(name_of("temperature_fan chamber_fan") == "Chamber Cooling Fan");
        CHECK(name_of("fan_generic nevermore") == "Chamber Fan");
    }

    SECTION("a role fan whose own name is its role label gets no suffix repeating it") {
        auto* config = Config::get_instance();
        const std::string key = config->df() + "fans/names/fan_generic bento_mini";
        const std::string orig = config->get<std::string>(key, "");
        config->set(key, std::string("Exhaust Fan"));

        helix::FanRoleConfig roles;
        roles.exhaust_fan = "fan_generic exhaust_fan";
        state.fan_state().init_fans({"fan_generic exhaust_fan", "fan_generic bento_mini"}, roles);
        REQUIRE(name_of("fan_generic bento_mini") == "Exhaust Fan");
        CHECK(name_of("fan_generic exhaust_fan") == "Exhaust Fan");

        config->set(key, orig);
    }
}

TEST_CASE("Fan labels: every role at every length", "[fan][fan_labels]") {
    struct Row {
        FanRole role;
        const char* chip;
        const char* word;
        const char* full;
    };
    const Row rows[] = {
        {FanRole::Part, "Part", "Part", "Part Fan"},
        {FanRole::Hotend, "HE", "Hotend", "Hotend Fan"},
        {FanRole::Chamber, "Chamber", "Chamber", "Chamber Fan"},
        {FanRole::Exhaust, "Exhaust", "Exhaust", "Exhaust Fan"},
        {FanRole::Aux, "Aux", "Aux", "Aux Fan"},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.role));
        CHECK(std::string(fan_role_label(row.role, FanLabelLength::Chip)) == row.chip);
        CHECK(std::string(fan_role_label(row.role, FanLabelLength::Word)) == row.word);
        CHECK(std::string(fan_role_label(row.role, FanLabelLength::Full)) == row.full);
    }
}

TEST_CASE("Fan labels: a type pill reads as the role its type fills", "[fan][fan_labels]") {
    CHECK(std::string(fan_type_label(FanType::PART_COOLING)) == "Part");
    CHECK(std::string(fan_type_label(FanType::HEATER_FAN)) == "HE");
    CHECK(std::string(fan_type_label(FanType::CONTROLLER_FAN)) == "Controller");
    CHECK(std::string(fan_type_label(FanType::TEMPERATURE_FAN)) == "Temp");
    CHECK(std::string(fan_type_label(FanType::GENERIC_FAN)) == "Generic");
    CHECK(std::string(fan_type_label(FanType::OUTPUT_PIN_FAN)) == "Output Pin");
}

TEST_CASE("Fan role config: a configured aux fan is named by its role",
          "[fan][role_config][display_name]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles;
    roles.aux_fan = "fan_generic nevermore";
    state.fan_state().init_fans({"fan", "fan_generic nevermore"}, roles);

    const auto& fans = state.fan_state().get_fans();
    REQUIRE(fans.size() == 2);
    CHECK(fans[0].display_name == "Part Cooling Fan");
    CHECK(fans[1].display_name == "Aux Fan");
}

TEST_CASE("Fan role config: empty roles uses default behavior", "[fan][role_config]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Default-constructed FanRoleConfig has empty strings
    helix::FanRoleConfig roles;

    state.fan_state().init_fans({"fan", "fan_generic Fanm106"}, roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("without role config, fan_generic is GENERIC_FAN") {
        REQUIRE(fans[1].type == helix::FanType::GENERIC_FAN);
    }

    SECTION("without role config, fan_generic gets auto-generated name") {
        REQUIRE(fans[1].display_name == "Fanm106 Fan");
    }
}

TEST_CASE("Fan role config: configured part fan updates hero slider subject",
          "[fan][role_config][update]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic Fanm106";

    state.fan_state().init_fans({"fan_generic Fanm106"}, roles);

    SECTION("configured part fan speed updates main fan_speed subject") {
        json status = {{"fan_generic Fanm106", {{"speed", 0.69}}}};
        state.update_from_status(status);

        // Main hero slider subject should reflect configured part fan speed
        REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 69);
    }

    SECTION("per-fan subject also updates") {
        json status = {{"fan_generic Fanm106", {{"speed", 0.42}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(
                    state.fan_state().get_fan_speed_subject("fan_generic Fanm106")) == 42);
    }
}

TEST_CASE("Fan role config: bare 'fan' skipped when different part fan configured",
          "[fan][role_config]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic fanM106";

    state.fan_state().init_fans({"fan", "fan_generic fanM106", "heater_fan heat_fan"}, roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("bare 'fan' is excluded from fans list") {
        REQUIRE(fans.size() == 2);
        REQUIRE(fans[0].object_name == "fan_generic fanM106");
        REQUIRE(fans[1].object_name == "heater_fan heat_fan");
    }

    SECTION("no per-fan subject created for bare 'fan'") {
        REQUIRE(state.fan_state().get_fan_speed_subject("fan") == nullptr);
    }

    SECTION("configured part fan subject exists") {
        REQUIRE(state.fan_state().get_fan_speed_subject("fan_generic fanM106") != nullptr);
    }
}

TEST_CASE("Fan role config: bare 'fan' NOT skipped when it IS the part fan", "[fan][role_config]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles;
    roles.part_fan = "fan";

    state.fan_state().init_fans({"fan", "heater_fan heat_fan"}, roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("bare 'fan' is included when it IS the configured part fan") {
        REQUIRE(fans.size() == 2);
        REQUIRE(fans[0].object_name == "fan");
        REQUIRE(fans[1].object_name == "heater_fan heat_fan");
    }

    SECTION("per-fan subject exists for bare 'fan'") {
        REQUIRE(state.fan_state().get_fan_speed_subject("fan") != nullptr);
    }
}

TEST_CASE("Fan role config: bare 'fan' NOT skipped when roles are empty (default)",
          "[fan][role_config]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::FanRoleConfig roles; // default: part_fan is empty

    state.fan_state().init_fans({"fan", "heater_fan heat_fan"}, roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("bare 'fan' is included with default (empty) role config") {
        REQUIRE(fans.size() == 2);
        REQUIRE(fans[0].object_name == "fan");
    }
}

TEST_CASE("Fan role config: canonical 'fan' part_fan does not create redundant override",
          "[fan][role_config]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // When the configured part fan IS the canonical "fan", don't add a role override
    // (it already has a direct mapping to "Part Cooling Fan")
    helix::FanRoleConfig roles;
    roles.part_fan = "fan";

    state.fan_state().init_fans({"fan"}, roles);

    const auto& fans = state.fan_state().get_fans();

    SECTION("canonical fan keeps direct mapping name") {
        REQUIRE(fans[0].display_name == "Part Cooling Fan");
    }

    SECTION("still classified as PART_COOLING") {
        REQUIRE(fans[0].type == helix::FanType::PART_COOLING);
    }
}

TEST_CASE("Fan characterization: output_pin fan type classification",
          "[characterization][fan][type][output_pin]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans(
        {"output_pin fan0", "output_pin fan1", "output_pin fan2", "heater_fan hotend_fan"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("output_pin fan0 is OUTPUT_PIN_FAN type") {
        REQUIRE(fans[0].type == FanType::OUTPUT_PIN_FAN);
    }

    SECTION("output_pin fan1 is OUTPUT_PIN_FAN type") {
        REQUIRE(fans[1].type == FanType::OUTPUT_PIN_FAN);
    }

    SECTION("output_pin fan2 is OUTPUT_PIN_FAN type") {
        REQUIRE(fans[2].type == FanType::OUTPUT_PIN_FAN);
    }

    SECTION("OUTPUT_PIN_FAN is controllable") {
        REQUIRE(fans[0].is_controllable == true);
    }

    SECTION("heater_fan is still HEATER_FAN") {
        REQUIRE(fans[3].type == FanType::HEATER_FAN);
    }
}

TEST_CASE("Fan characterization: FanInfo rpm field", "[characterization][fan][rpm]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"output_pin fan0"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("rpm is nullopt by default") {
        REQUIRE_FALSE(fans[0].rpm.has_value());
    }
}

TEST_CASE("Fan characterization: output_pin fan speed from value field",
          "[characterization][fan][update][output_pin]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"output_pin fan0", "output_pin fan1", "heater_fan hotend_fan"});

    SECTION("output_pin value 1.0 -> 100%") {
        json status = {{"output_pin fan0", {{"value", 1.0}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 100);
    }

    SECTION("output_pin value 0.5 -> 50%") {
        json status = {{"output_pin fan0", {{"value", 0.5}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 50);
    }

    SECTION("output_pin value 0.0 -> 0%") {
        json status = {{"output_pin fan0", {{"value", 0.0}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 0);
    }

    SECTION("multiple output_pin updates in one status") {
        json status = {{"output_pin fan0", {{"value", 0.75}}},
                       {"output_pin fan1", {{"value", 0.25}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 75);
        REQUIRE(fans[1].speed_percent == 25);
    }

    SECTION("output_pin update does not affect heater_fan") {
        json status = {{"output_pin fan0", {{"value", 1.0}}},
                       {"heater_fan hotend_fan", {{"speed", 0.5}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].speed_percent == 100); // output_pin fan0
        REQUIRE(fans[2].speed_percent == 50);  // heater_fan hotend_fan
    }
}

TEST_CASE("Fan characterization: fan_feedback RPM updates",
          "[characterization][fan][update][fan_feedback]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"output_pin fan0", "output_pin fan1", "output_pin fan2"});
    // The slot-to-fan map comes from the printer's config (test_fan_tachometers.cpp);
    // here it is given so only the routing is under test.
    state.fan_state().set_tachometers({{"fan_feedback", "fan2_speed", "output_pin fan0"},
                                       {"fan_feedback", "fan0_speed", "output_pin fan1"}});

    SECTION("fan_feedback fields land on the fans the map names") {
        json status = {
            {"fan_feedback", {{"fan0_speed", 16000}, {"fan1_speed", 3692}, {"fan2_speed", 0}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE(fans[0].rpm == std::optional<int>(0));
        REQUIRE(fans[1].rpm == std::optional<int>(16000));
        REQUIRE_FALSE(fans[2].rpm.has_value());
    }

    SECTION("fan_feedback for unknown fanN is ignored") {
        json status = {{"fan_feedback", {{"fan5_speed", 1000}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE_FALSE(fans[0].rpm.has_value());
    }

    SECTION("fan_feedback with non-numeric value is ignored") {
        json status = {{"fan_feedback", {{"fan2_speed", nullptr}}}};
        state.update_from_status(status);

        const auto& fans = state.fan_state().get_fans();
        REQUIRE_FALSE(fans[0].rpm.has_value());
    }
}

TEST_CASE("Fan characterization: Klipper rpm field on tachometer fans (#2071)",
          "[characterization][fan][update][rpm]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan", "fan_generic aux",
                                 "controller_fan board_fan", "temperature_fan chamber"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("every speed-reporting fan type reads rpm, rounded to an integer") {
        state.update_from_status({{"fan", {{"speed", 0.5}, {"rpm", 4200.4}}},
                                  {"heater_fan hotend_fan", {{"speed", 1.0}, {"rpm", 7800.6}}},
                                  {"fan_generic aux", {{"speed", 0.3}, {"rpm", 1500.0}}},
                                  {"controller_fan board_fan", {{"speed", 1.0}, {"rpm", 3000.0}}},
                                  {"temperature_fan chamber", {{"speed", 0.2}, {"rpm", 900.0}}}});

        REQUIRE(fans[0].rpm == std::optional<int>(4200));
        REQUIRE(fans[1].rpm == std::optional<int>(7801));
        REQUIRE(fans[2].rpm == std::optional<int>(1500));
        REQUIRE(fans[3].rpm == std::optional<int>(3000));
        REQUIRE(fans[4].rpm == std::optional<int>(900));
    }

    SECTION("rpm arrives in an update without speed") {
        state.update_from_status({{"heater_fan hotend_fan", {{"rpm", 6000.0}}}});
        REQUIRE(fans[1].rpm == std::optional<int>(6000));
    }

    SECTION("a fan with no tachometer reports rpm null: no reading, never 0") {
        state.update_from_status({{"fan", {{"speed", 0.5}, {"rpm", nullptr}}}});
        REQUIRE_FALSE(fans[0].rpm.has_value());
    }

    SECTION("a stopped tachometer fan reads 0, not no reading") {
        state.update_from_status({{"fan", {{"speed", 0.0}, {"rpm", 0.0}}}});
        REQUIRE(fans[0].rpm == std::optional<int>(0));
    }

    SECTION("an update without rpm keeps the last known value") {
        state.update_from_status({{"fan", {{"speed", 0.5}, {"rpm", 4200.0}}},
                                  {"heater_fan hotend_fan", {{"rpm", 7000.0}}}});
        state.update_from_status(
            {{"fan", {{"speed", 0.6}}}, {"heater_fan hotend_fan", {{"speed", 1.0}}}});
        REQUIRE(fans[0].rpm == std::optional<int>(4200));
        REQUIRE(fans[1].rpm == std::optional<int>(7000));
    }

    SECTION("rpm null after a reading clears it") {
        state.update_from_status({{"fan", {{"rpm", 4200.0}}}});
        state.update_from_status({{"fan", {{"rpm", nullptr}}}});
        REQUIRE_FALSE(fans[0].rpm.has_value());
    }

    SECTION("fan_rpm_version ticks only when a reading changes") {
        lv_subject_t* ver = state.fan_state().get_fan_rpm_version_subject();
        const int v0 = lv_subject_get_int(ver);
        state.update_from_status({{"fan", {{"rpm", 4200.0}}}});
        CHECK(lv_subject_get_int(ver) == v0 + 1);
        state.update_from_status({{"fan", {{"rpm", 4200.0}}}});
        CHECK(lv_subject_get_int(ver) == v0 + 1);
        state.update_from_status({{"fan", {{"rpm", nullptr}}}});
        CHECK(lv_subject_get_int(ver) == v0 + 2);
    }

    SECTION("a non-numeric rpm is ignored") {
        state.update_from_status({{"fan", {{"rpm", 4200.0}}}});
        state.update_from_status({{"fan", {{"rpm", "fast"}}}});
        REQUIRE(fans[0].rpm == std::optional<int>(4200));
    }
}

TEST_CASE("Fan characterization: fan_feedback and Klipper rpm on one printer (#2071)",
          "[characterization][fan][update][rpm][fan_feedback]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans(
        {"output_pin fan0", "heater_fan hotend_fan", "heater_fan chamber_fan"});
    state.fan_state().set_tachometers({{"fan_feedback", "fan2_speed", "output_pin fan0"},
                                       {"fan_feedback", "fan0_speed", "heater_fan chamber_fan"}});
    const auto& fans = state.fan_state().get_fans();

    // The tachometer map owns the fans it names; Klipper's rpm reaches only the fan
    // objects that publish it, so neither source overwrites the other.
    state.update_from_status({{"fan_feedback", {{"fan2_speed", 16000}, {"fan0_speed", 2400}}},
                              {"output_pin fan0", {{"value", 1.0}, {"rpm", 5.0}}},
                              {"heater_fan hotend_fan", {{"speed", 1.0}, {"rpm", 7000.0}}}});

    REQUIRE(fans[0].rpm == std::optional<int>(16000));
    REQUIRE(fans[1].rpm == std::optional<int>(7000));
    REQUIRE(fans[2].rpm == std::optional<int>(2400));

    SECTION("the fan object's own null rpm does not erase a tachometer reading") {
        // Klipper publishes rpm null for a heater_fan without a tachometer_pin.
        state.update_from_status({{"heater_fan chamber_fan", {{"speed", 1.0}, {"rpm", nullptr}}}});
        REQUIRE(fans[2].rpm == std::optional<int>(2400));
    }
}

TEST_CASE("Fan characterization: duplicate chamber_fan disambiguated by role",
          "[characterization][fan][names][chamber]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // A Creality K2 Plus exposes TWO distinct Klipper objects that share the
    // suffix "chamber_fan": the PTC heater element's cooling fan and the chamber
    // cooling fan. Both must read as distinct, role-specific names rather than
    // colliding on a flat "Chamber Fan".
    state.fan_state().init_fans({"heater_fan chamber_fan", "temperature_fan chamber_fan"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("heater_fan chamber_fan reads as 'Chamber Heater Fan'") {
        REQUIRE(fans[0].display_name == "Chamber Heater Fan");
    }

    SECTION("temperature_fan chamber_fan reads as 'Chamber Cooling Fan'") {
        REQUIRE(fans[1].display_name == "Chamber Cooling Fan");
    }

    SECTION("the two chamber fans have distinct names") {
        REQUIRE(fans[0].display_name != fans[1].display_name);
    }
}

TEST_CASE("Fan characterization: single chamber fan still reads sensibly",
          "[characterization][fan][names][chamber]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    SECTION("lone heater_fan chamber_fan reads as 'Chamber Heater Fan'") {
        state.fan_state().init_fans({"heater_fan chamber_fan"});
        REQUIRE(state.fan_state().get_fans()[0].display_name == "Chamber Heater Fan");
    }

    SECTION("lone temperature_fan chamber_fan reads as 'Chamber Cooling Fan'") {
        state.fan_state().init_fans({"temperature_fan chamber_fan"});
        REQUIRE(state.fan_state().get_fans()[0].display_name == "Chamber Cooling Fan");
    }

    SECTION("a user-set custom name still wins over role disambiguation") {
        auto* config = Config::get_instance();
        const std::string name_key = config->df() + "fans/names/heater_fan chamber_fan";
        const std::string name_orig = config->get<std::string>(name_key, "");
        config->set(name_key, std::string("My Fan"));

        state.fan_state().init_fans({"heater_fan chamber_fan"});
        REQUIRE(state.fan_state().get_fans()[0].display_name == "My Fan");

        config->set(name_key, name_orig); // restore
    }
}

TEST_CASE("Fan characterization: custom display names from config",
          "[characterization][fan][names]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Simulate saved custom names in config
    auto* config = Config::get_instance();
    const std::string key0 = config->df() + "fans/names/output_pin fan0";
    const std::string key1 = config->df() + "fans/names/output_pin fan1";
    const std::string orig0 = config->get<std::string>(key0, "");
    const std::string orig1 = config->get<std::string>(key1, "");
    config->set(key0, std::string("Part Fan"));
    config->set(key1, std::string("Electronics Fan"));

    state.fan_state().init_fans({"output_pin fan0", "output_pin fan1", "output_pin fan2"});

    const auto& fans = state.fan_state().get_fans();

    SECTION("fan with custom name uses it") {
        REQUIRE(fans[0].display_name == "Part Fan");
        REQUIRE(fans[1].display_name == "Electronics Fan");
    }

    SECTION("fan without custom name gets auto-generated name") {
        // fan2 has no custom name, should get default
        REQUIRE_FALSE(fans[2].display_name.empty());
    }

    // Restore original values
    config->set(key0, orig0);
    config->set(key1, orig1);
}

// ============================================================================
// Task 4: FanRoleConfig::from_config with live fan list (auto-heal stale roles)
// ============================================================================

TEST_CASE("FanRoleConfig::from_config auto-heals stale part fan to live fan",
          "[characterization][fan][role][hwrole]") {
    lv_init_safe();
    Config* cfg = Config::get_instance();
    const std::string key = cfg->df() + "fans/part";
    const std::string orig = cfg->get<std::string>(key, "");
    cfg->set<std::string>(key, std::string("output_pin fan0"));

    FanRoleConfig roles = FanRoleConfig::from_config(
        cfg, {"fan", "heater_fan hotend_fan", "fan_generic Aux_Cooling_Fan"});

    REQUIRE(roles.part_fan == "fan");

    // Restore
    cfg->set<std::string>(key, orig);
}

TEST_CASE("init_fans: healed roles correctly register 'fan' subject when stale role is restored",
          "[characterization][fan][role][hwrole]") {
    // Exercises the real path: Config has a stale role, from_config heals it, and the
    // healed roles are passed to init_fans so the subject for the correct fan is created.
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    Config* cfg = Config::get_instance();
    const std::string key = cfg->df() + "fans/part";
    const std::string orig = cfg->get<std::string>(key, "");
    cfg->set<std::string>(key, std::string("output_pin fan0")); // stale role

    FanRoleConfig roles = FanRoleConfig::from_config(cfg, {"fan", "heater_fan hotend_fan"});
    // from_config must have healed the stale role to the canonical "fan"
    REQUIRE(roles.part_fan == "fan");

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"}, roles);

    // The healed part fan subject must exist
    REQUIRE(state.fan_state().get_fan_speed_subject("fan") != nullptr);

    // Restore
    cfg->set<std::string>(key, orig);
}

TEST_CASE("init_fans keeps [fan] when part role points to an absent object",
          "[characterization][fan][role][hwrole]") {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Defense in depth: a role that resolution did NOT touch (set directly), naming
    // an object absent from the discovered list, must NOT cause [fan] to be skipped.
    FanRoleConfig roles;
    roles.part_fan = "output_pin fan0"; // absent from fan_objects below

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"}, roles);

    REQUIRE(state.fan_state().get_fan_speed_subject("fan") != nullptr); // not skipped
}

// ============================================================================
// #1181: update_fan_speed() must write the per-fan subject unconditionally,
// never gated on the struct comparison.
//
// These two force a struct/subject split by hand. No supported path produces
// one — init_fans() carries both forward together — so read them as locking the
// property, not as reproducing a field scenario: a gated write can only restore
// the subject when the struct also moves, so any divergence that did arise
// would be permanent on a differential feed. The re-apply scenario that
// actually caused #1181 is covered further down.
// ============================================================================

TEST_CASE("Fan subject is not gated on the struct comparison (#1181)",
          "[fan][reinit][subject_sync]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan"});

    // Fan ramps to 100% — struct and subject agree.
    state.update_from_status({{"fan", {{"speed", 1.0}}}});
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 100);

    // Force a split no production path creates: subject to 0, struct still 100.
    lv_subject_set_int(state.fan_state().get_fan_speed_subject("fan"), 0);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 0);

    // Now push the SAME speed. With the old struct-gated code, the gate
    // (fan.speed_percent(100) != 100) would be FALSE and the subject would
    // stay at 0 forever. The fix writes the subject unconditionally.
    state.update_from_status({{"fan", {{"speed", 1.0}}}});
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 100);
}

TEST_CASE("Fan subject always reflects latest update even when struct unchanged (#1181)",
          "[fan][update][subject_sync]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "heater_fan hotend_fan"});

    // Set both fans to known values.
    state.update_from_status({{"fan", {{"speed", 0.8}}}});
    state.update_from_status({{"heater_fan hotend_fan", {{"speed", 0.6}}}});

    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 80);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) ==
            60);

    // Same forced split as above, with a second fan present to prove the
    // unconditional write stays scoped to the fan that was updated.
    lv_subject_set_int(state.fan_state().get_fan_speed_subject("fan"), 0);

    // Push the same 80% again. Old code: struct(80) != 80 → false → subject
    // stays 0. New code: subject written unconditionally → 80.
    state.update_from_status({{"fan", {{"speed", 0.8}}}});
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 80);

    // heater_fan should be unaffected.
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("heater_fan hotend_fan")) ==
            60);
}

// ============================================================================
// #1181: a re-init must not amnesia a fan that is still spinning.
//
// reapply_hardware_roles() calls init_fans() with the subscription already
// live, and Moonraker's notify_status_update is DIFFERENTIAL — a fan holding a
// steady speed reports nothing afterwards. If init_fans() zeroes speed_percent
// and ever_ran, there is no event that ever restores them, so both the speed
// readout and the part-fan classification stay wrong indefinitely.
// ============================================================================

TEST_CASE("Steady-speed fan survives a role re-apply with no new status update (#1181)",
          "[fan][reinit][subject_sync]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan"});
    state.update_from_status({{"fan", {{"speed", 0.6}}}});
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 60);

    // Same fan list, same physical fan — this is reapply_hardware_roles(), not a
    // new printer. Nothing follows it, because 60% is unchanged and the feed is
    // differential.
    state.fan_state().init_fans({"fan"});

    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 60);
}

TEST_CASE("apply_roles re-shadows and un-shadows bare [fan] from the discovered list",
          "[fan][reinit][roles]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto names = [&state]() {
        std::vector<std::string> out;
        for (const auto& f : state.fan_state().get_fans())
            out.push_back(f.object_name);
        return out;
    };
    auto has = [&names](const std::string& n) {
        auto v = names();
        return std::find(v.begin(), v.end(), n) != v.end();
    };

    state.fan_state().init_fans({"fan", "fan_generic part_cooling"});
    REQUIRE(has("fan"));

    // Naming the generic fan as part cooling shadows the bare [fan].
    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic part_cooling";
    state.fan_state().apply_roles(roles);
    REQUIRE_FALSE(has("fan"));
    REQUIRE(has("fan_generic part_cooling"));

    // Handing the role back must bring it home. This is the assertion that needs
    // the retained discovery list: [fan] is no longer in fans_, so nothing else
    // remembers it was ever there.
    helix::FanRoleConfig back;
    back.part_fan = "fan";
    state.fan_state().apply_roles(back);
    REQUIRE(has("fan"));
}

TEST_CASE("apply_roles carries live readings, like any other re-init (#1181)",
          "[fan][reinit][roles]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.fan_state().init_fans({"fan", "fan_generic aux"});
    state.update_from_status({{"fan_generic aux", {{"speed", 0.4}}}});
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan_generic aux")) == 40);

    helix::FanRoleConfig roles;
    roles.chamber_fan = "fan_generic aux";
    state.fan_state().apply_roles(roles);

    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan_generic aux")) == 40);
}

TEST_CASE("Promoted part fan survives a role re-apply (#1181)", "[fan][reinit][classification]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // The "stale [fan]" shape #1124 was about: bare [fan] exists but never
    // reports, and the real part cooler is a named generic fan.
    state.fan_state().init_fans({"fan", "fan_generic part_cooling"});
    state.update_from_status({{"fan_generic part_cooling", {{"speed", 0.6}}}});
    REQUIRE(state.fan_state().classify_primary_fans().part == "fan_generic part_cooling");

    // After a re-apply the promotion must hold. Losing ever_ran drops the slot
    // back to the front-most commandable fan — the dead [fan], sitting at 0% —
    // which is the compact row frozen at 0% while All Fans stays correct.
    state.fan_state().init_fans({"fan", "fan_generic part_cooling"});

    REQUIRE(state.fan_state().classify_primary_fans().part == "fan_generic part_cooling");
}

// ============================================================================
// Role display names
// ============================================================================

TEST_CASE("Fan role display names cover every assigned role", "[fan][roles][display]") {
    lv_init_safe();

    helix::PrinterFanState fans;
    fans.init_subjects(/*register_xml=*/false);

    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic fanM106";
    roles.hotend_fan = "heater_fan heat_fan";
    roles.chamber_fan = "fan_generic chamber_fan";
    roles.exhaust_fan = "fan_generic external_fan";
    roles.aux_fan = "fan_generic internal_fan";

    fans.init_fans({"fan_generic fanM106", "heater_fan heat_fan", "fan_generic chamber_fan",
                    "fan_generic external_fan", "fan_generic internal_fan"},
                   roles);

    auto name_of = [&fans](const std::string& object_name) {
        for (const auto& f : fans.get_fans()) {
            if (f.object_name == object_name) {
                return f.display_name;
            }
        }
        return std::string{"<not discovered>"};
    };

    CHECK(name_of("fan_generic fanM106") == "Part Fan");
    CHECK(name_of("heater_fan heat_fan") == "Hotend Fan");
    CHECK(name_of("fan_generic chamber_fan") == "Chamber Fan");
    CHECK(name_of("fan_generic external_fan") == "Exhaust Fan");
    CHECK(name_of("fan_generic internal_fan") == "Aux Fan");
}
