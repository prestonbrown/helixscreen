// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "printer_fan_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// Test access helpers — keep test-only mutators out of the production API.
namespace helix {
class PrinterFanStateTestAccess {
  public:
    static void set_fans(PrinterFanState& state, std::vector<FanInfo> fans) {
        state.fans_ = std::move(fans);
    }
    static void refresh_primary_fans(PrinterFanState& state) {
        state.refresh_primary_fans_selection();
    }
};
} // namespace helix

namespace {
FanInfo fan(const char* name, FanType type, int speed = 0, bool ever_ran = false) {
    const bool commandable = type == FanType::PART_COOLING || type == FanType::GENERIC_FAN ||
                             type == FanType::OUTPUT_PIN_FAN;
    return FanInfo{name, name, type, speed, commandable, std::nullopt, ever_ran};
}
} // namespace

// controller_fan and temperature_fan are auto-controlled by Klipper, so they can never be the
// M106 part fan.
TEST_CASE_METHOD(HelixTestFixture, "classify_primary_fans: which fan takes each slot",
                 "[fan_state][drift]") {
    const auto part = [](int speed = 0, bool ran = false) {
        return fan("fan", FanType::PART_COOLING, speed, ran);
    };
    const auto hotend = [](int speed = 0) {
        return fan("heater_fan hotend_fan", FanType::HEATER_FAN, speed);
    };
    const auto board = [](int speed) {
        return fan("controller_fan board", FanType::CONTROLLER_FAN, speed);
    };
    const auto chamber = fan("temperature_fan chamber", FanType::TEMPERATURE_FAN);
    const auto pin = [](int speed) {
        return fan("output_pin fan0", FanType::OUTPUT_PIN_FAN, speed);
    };
    const auto nevermore = fan("fan_generic nevermore", FanType::GENERIC_FAN, 40);

    struct Row {
        const char* name;
        std::vector<FanInfo> fans;
        std::string part, hotend, aux;
    };
    const Row rows[] = {
        {"one of each",
         {part(50), hotend(80), nevermore},
         "fan",
         "heater_fan hotend_fan",
         "fan_generic nevermore"},
        {"a part fan alone", {part(50)}, "fan", "", ""},
        {"first part fan, not extras",
         {part(), fan("fan_generic part2", FanType::PART_COOLING)},
         "fan",
         "",
         ""},
        {"no fans", {}, "", "", ""},
        {"lone controller fan", {board(0)}, "", "", "controller_fan board"},
        {"lone temperature fan", {chamber}, "", "", "temperature_fan chamber"},
        {"lone generic fan", {nevermore}, "fan_generic nevermore", "", ""},
        {"lone named pin fan", {pin(80)}, "output_pin fan0", "", ""},
        // A bare "fan" stuck at 0% beside the real, named part fan.
        {"named fan over a stuck bare fan",
         {pin(80), part(), board(30)},
         "output_pin fan0",
         "",
         "controller_fan board"},
        {"heater fan discovered first",
         {hotend(100), part(60)},
         "fan",
         "heater_fan hotend_fan",
         ""},
        // #1124, Sovol SV08.
        {"bare fan over idle auto fans",
         {board(30), chamber, part(), hotend()},
         "fan",
         "heater_fan hotend_fan",
         "controller_fan board"},
        {"running bare fan", {board(40), part(100)}, "fan", "", "controller_fan board"},
        {"idle commandable fan leaves bare fan", {part(), pin(0)}, "fan", "", "output_pin fan0"},
        {"running commandable fan takes a stale bare fan's slot",
         {part(), pin(90)},
         "output_pin fan0",
         "",
         ""},
        // It has run and is momentarily off (first layer, bridge).
        {"a part fan that has run keeps the slot",
         {part(0, true), nevermore},
         "fan",
         "",
         "fan_generic nevermore"},
        {"commandable aux over auto-controlled",
         {chamber, part(100), nevermore, fan("temperature_fan MCU_fan", FanType::TEMPERATURE_FAN),
          hotend()},
         "fan",
         "heater_fan hotend_fan",
         "fan_generic nevermore"},
    };
    PrinterFanState state;
    for (const auto& row : rows) {
        CAPTURE(row.name);
        PrinterFanStateTestAccess::set_fans(state, row.fans);
        const auto picked = state.classify_primary_fans();
        CHECK(picked.part == row.part);
        CHECK(picked.hotend == row.hotend);
        CHECK(picked.aux == row.aux);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "primary_fans_version bumps when the part-fan selection changes (#1124)",
                 "[fan_state][drift]") {
    // The print-status compact row re-binds on primary_fans_version. It must tick
    // when a fan start/stop changes which fan owns the part slot.
    PrinterFanState state;
    state.init_subjects(false);
    auto* ver = state.get_primary_fans_version_subject();
    REQUIRE(ver != nullptr);

    std::vector<FanInfo> idle;
    idle.push_back({"fan", "Part", FanType::PART_COOLING, 0, true, std::nullopt});
    idle.push_back({"output_pin fan0", "Fan 0", FanType::OUTPUT_PIN_FAN, 0, true, std::nullopt});
    PrinterFanStateTestAccess::set_fans(state, idle);
    PrinterFanStateTestAccess::refresh_primary_fans(state);
    int v_idle = lv_subject_get_int(ver);
    REQUIRE(state.classify_primary_fans().part == "fan");

    // The commandable fan spins up → part slot must move to it and version tick.
    std::vector<FanInfo> running;
    running.push_back({"fan", "Part", FanType::PART_COOLING, 0, true, std::nullopt});
    running.push_back(
        {"output_pin fan0", "Fan 0", FanType::OUTPUT_PIN_FAN, 90, true, std::nullopt});
    PrinterFanStateTestAccess::set_fans(state, running);
    PrinterFanStateTestAccess::refresh_primary_fans(state);
    REQUIRE(lv_subject_get_int(ver) > v_idle);
    REQUIRE(state.classify_primary_fans().part == "output_pin fan0");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "classify_primary_fans: part fan that has run stays selected when idle (#1124)",
                 "[fan_state][drift]") {
    // Sticky selection: the bare [fan] has run (ever_ran) but is momentarily off
    // (first layer / bridge) while a running fan_generic (Nevermore) spins. The
    // part slot must stay on [fan], NOT flick to the running auxiliary fan.
    PrinterFanState state;
    std::vector<FanInfo> fans;
    // {name, display, type, speed, controllable, rpm, ever_ran}
    fans.push_back({"fan", "Part", FanType::PART_COOLING, 0, true, std::nullopt, true});
    fans.push_back({"fan_generic nevermore", "Nevermore", FanType::GENERIC_FAN, 40, true,
                    std::nullopt, false});
    PrinterFanStateTestAccess::set_fans(state, fans);

    auto picked = state.classify_primary_fans();
    REQUIRE(picked.part == "fan");                  // sticky: stays on the proven part fan
    REQUIRE(picked.aux == "fan_generic nevermore"); // the running commandable fan goes to aux
}

TEST_CASE_METHOD(
    HelixTestFixture,
    "classify_primary_fans: aux prefers commandable fan over auto-controlled (SV08, #1124)",
    "[fan_state][drift]") {
    // Full Sovol SV08 fan set in real discovery order. The aux slot must surface
    // the user-commandable Nevermore, not the idle chamber temperature_fan that
    // sorts ahead of it.
    PrinterFanState state;
    std::vector<FanInfo> fans;
    fans.push_back(
        {"temperature_fan chamber", "Chamber", FanType::TEMPERATURE_FAN, 0, false, std::nullopt});
    fans.push_back({"fan", "Part", FanType::PART_COOLING, 100, true, std::nullopt});
    fans.push_back(
        {"fan_generic nevermore", "Nevermore", FanType::GENERIC_FAN, 40, true, std::nullopt});
    fans.push_back(
        {"temperature_fan MCU_fan", "MCU", FanType::TEMPERATURE_FAN, 0, false, std::nullopt});
    fans.push_back(
        {"heater_fan hotend_fan", "Hotend", FanType::HEATER_FAN, 0, false, std::nullopt});
    PrinterFanStateTestAccess::set_fans(state, fans);

    auto picked = state.classify_primary_fans();
    REQUIRE(picked.part == "fan");
    REQUIRE(picked.hotend == "heater_fan hotend_fan");
    REQUIRE(picked.aux == "fan_generic nevermore");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "possible_primary_fan_slots answers for the fan set, not today's assignment",
                 "[fan_state]") {
    PrinterFanState state;
    const auto slots = [&](std::vector<FanInfo> fans) {
        PrinterFanStateTestAccess::set_fans(state, std::move(fans));
        return state.possible_primary_fan_slots();
    };
    SECTION("a part fan, a hotend fan and a generic fan fill all three") {
        const auto s =
            slots({fan("fan", FanType::PART_COOLING), fan("heater_fan he", FanType::HEATER_FAN),
                   fan("fan_generic aux", FanType::GENERIC_FAN)});
        CHECK(s.part);
        CHECK(s.hotend);
        CHECK(s.aux);
    }
    SECTION("the only commandable fan always holds the part slot") {
        const auto s = slots({fan("fan_generic aux", FanType::GENERIC_FAN)});
        CHECK(s.part);
        CHECK_FALSE(s.hotend);
        CHECK_FALSE(s.aux);
    }
    SECTION("a second aux-type fan beside it can fill aux") {
        const auto s = slots({fan("fan_generic aux", FanType::GENERIC_FAN),
                              fan("controller_fan mcu", FanType::CONTROLLER_FAN)});
        CHECK(s.part);
        CHECK(s.aux);
    }
    SECTION("a hotend fan alone fills only its slot") {
        const auto s = slots({fan("heater_fan he", FanType::HEATER_FAN)});
        CHECK_FALSE(s.part);
        CHECK(s.hotend);
        CHECK_FALSE(s.aux);
    }
    SECTION("a promoted generic fan leaves the aux slot empty, which stays possible") {
        auto fans = std::vector<FanInfo>{fan("fan", FanType::PART_COOLING),
                                         fan("fan_generic aux", FanType::GENERIC_FAN)};
        fans[1].speed_percent = 60;
        PrinterFanStateTestAccess::set_fans(state, fans);
        REQUIRE(state.classify_primary_fans().part == "fan_generic aux");
        CHECK(state.classify_primary_fans().aux.empty());
        CHECK(state.possible_primary_fan_slots().aux);
    }
    PrinterFanStateTestAccess::set_fans(state, {});
}
