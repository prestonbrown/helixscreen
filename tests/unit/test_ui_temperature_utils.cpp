// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_temperature_utils.h"

#include "config.h"
#include "moonraker_types.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::temperature_rules;
using namespace helix::ui::temperature;

TEST_CASE("Temperature Utils: validate_and_clamp_pair clamps each side on its own",
          "[temp_utils][validate][clamp]") {
    const struct {
        int current, target, clamped_current, clamped_target;
        bool accepted;
    } rows[] = {{200, 210, 200, 210, true},
                {180, 0, 180, 0, true},
                {-10, 210, 0, 210, false},
                {200, 350, 200, 300, false},
                {-50, 400, 0, 300, false}};
    for (const auto& row : rows) {
        CAPTURE(row.current, row.target);
        int current = row.current;
        int target = row.target;
        CHECK(validate_and_clamp_pair(current, target, 0, 300, "Test") == row.accepted);
        CHECK(current == row.clamped_current);
        CHECK(target == row.clamped_target);
    }
}

TEST_CASE("Temperature Utils: extrusion status is Ready or the degrees missing",
          "[temp_utils][safety]") {
    const struct {
        int current;
        const char* missing; ///< nullptr: ready to extrude
    } rows[] = {{250, nullptr}, {170, nullptr}, {169, "1"}, {160, "10"}, {25, "145"}};
    for (const auto& row : rows) {
        CAPTURE(row.current);
        const std::string status = get_extrusion_safety_status(row.current, 170);
        if (!row.missing) {
            CHECK(status == "Ready");
            continue;
        }
        CHECK(status.find("Heating") != std::string::npos);
        CHECK(status.find("below minimum") != std::string::npos);
        CHECK(status.find(row.missing) != std::string::npos);
    }
}

TEST_CASE("Temperature Utils: one decimal under 100, none from 100 up", "[temp_utils][format]") {
    // %.0f rounds half to even: 210.5 reads "210", 211.5 reads "212".
    const struct {
        float value;
        const char* number;
    } rows[] = {{0.0f, "0.0"},   {60.5f, "60.5"}, {60.99f, "61.0"},
                {99.9f, "99.9"}, {100.4f, "100"}, {210.5f, "210"},
                {211.5f, "212"}, {254.7f, "255"}, {-10.0f, "-10.0"}};
    char buf[32];
    for (const auto& row : rows) {
        CAPTURE(row.value);
        format_temp_number(row.value, buf, sizeof(buf));
        CHECK(std::string(buf) == row.number);
        format_temperature_f(row.value, buf, sizeof(buf));
        CHECK(std::string(buf) == std::string(row.number) + "°C");
    }

    const struct {
        float current, target;
        const char* want;
    } pairs[] = {{60.5f, 65.0f, "60.5 / 65.0°C"},
                 {254.7f, 215.0f, "255 / 215°C"},
                 {254.7f, 60.5f, "255 / 60.5°C"},
                 {180.6f, 0.0f, "181 / —°C"},
                 {180.6f, -1.0f, "181 / —°C"}};
    for (const auto& row : pairs) {
        CAPTURE(row.current, row.target);
        format_temperature_pair_f(row.current, row.target, buf, sizeof(buf));
        CHECK(std::string(buf) == row.want);
    }
}

// displayed_deci() — the reading as it actually renders
//
// format_temp_number() drops the decimal at and above 100C, so the number on a
// card is a ROUNDED value, so the heating color and the status word beside it
// must derive from the rounded reading too. displayed_deci() is the single place
// that snaps a reading to the precision the UI shows, so all three agree.

TEST_CASE("Temperature Utils: format_temperature_range - AMS material temps",
          "[temp_utils][format]") {
    const struct {
        int min, max;
        bool with_unit;
        const char* want;
    } rows[] = {
        {200, 230, true, "200-230°C"},
        {230, 200, true, "200-230°C"}, // ends in the wrong order are swapped
        {60, 60, true, "60°C"},
        {0, 215, true, "215°C"}, // unset min
        {205, 0, true, "205°C"}, // unset max
        {0, 0, true, "0°C"},
        {35, 70, false, "35-70"}, // for a caller that states the unit
        {60, 60, false, "60"},
    };
    char buf[16];
    for (const auto& row : rows) {
        CAPTURE(row.min, row.max, row.with_unit);
        format_temperature_range(row.min, row.max, buf, sizeof(buf), row.with_unit);
        CHECK(std::string(buf) == row.want);
    }
}

// build_cooldown_gcode() Tests (#1768)

TEST_CASE("Temperature Utils: default cooldown turns off every extruder heater",
          "[temp_utils][cooldown]") {
    using helix::kDefaultCooldownGcode;
    using helix::ui::temperature::build_cooldown_gcode;

    SECTION("a six-tool printer gets one off line per extruder, in tool order") {
        // Unordered on purpose: PrinterTemperatureState keeps extruders in a hash map.
        const std::vector<std::string> extruders = {"extruder3", "extruder",  "extruder5",
                                                    "extruder1", "extruder4", "extruder2"};
        CHECK(build_cooldown_gcode(kDefaultCooldownGcode, extruders, "") ==
              std::string(kDefaultCooldownGcode) +
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=0"
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder2 TARGET=0"
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder3 TARGET=0"
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder4 TARGET=0"
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder5 TARGET=0");
    }

    SECTION("extruder10 sorts after extruder9") {
        const std::vector<std::string> extruders = {"extruder10", "extruder9", "extruder"};
        CHECK(build_cooldown_gcode(kDefaultCooldownGcode, extruders, "") ==
              std::string(kDefaultCooldownGcode) +
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder9 TARGET=0"
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder10 TARGET=0");
    }

    SECTION("a single-extruder printer sends the default text unchanged") {
        CHECK(build_cooldown_gcode(kDefaultCooldownGcode, {"extruder"}, "") ==
              kDefaultCooldownGcode);
        CHECK(build_cooldown_gcode(kDefaultCooldownGcode, {}, "") == kDefaultCooldownGcode);
    }

    SECTION("the primary extruder is never named twice") {
        const std::string out =
            build_cooldown_gcode(kDefaultCooldownGcode, {"extruder", "extruder1"}, "");
        const std::string line = "HEATER=extruder TARGET=0";
        CHECK(out.find(line) != std::string::npos);
        CHECK(out.find(line, out.find(line) + 1) == std::string::npos);
    }

    SECTION("the resolved chamber heater is still appended, after the extruders") {
        CHECK(build_cooldown_gcode(kDefaultCooldownGcode, {"extruder", "extruder1"},
                                   "heater_generic chamber") ==
              std::string(kDefaultCooldownGcode) +
                  "\nSET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=0"
                  "\nSET_HEATER_TEMPERATURE HEATER=chamber TARGET=0");
        CHECK(build_cooldown_gcode(kDefaultCooldownGcode, {"extruder"}, "heater_generic chamber") ==
              std::string(kDefaultCooldownGcode) +
                  "\nSET_HEATER_TEMPERATURE HEATER=chamber TARGET=0");
    }

    SECTION("a customized macro runs exactly as written") {
        CHECK(build_cooldown_gcode("MY_COOLDOWN", {"extruder", "extruder1", "extruder2"},
                                   "heater_generic chamber") == "MY_COOLDOWN");
        const std::string edited = std::string(kDefaultCooldownGcode) + "\nM107";
        CHECK(build_cooldown_gcode(edited, {"extruder", "extruder1"}, "") == edited);
    }
}

TEST_CASE("Temperature Utils: extrusion_floor_c rounds a fractional minimum up",
          "[temp_utils][safety]") {
    SafetyLimits limits;
    limits.min_extrude_temp_celsius = 180.5;
    CHECK(extrusion_floor_c(limits) == 181);

    limits.min_extrude_temp_celsius = 180.0;
    CHECK(extrusion_floor_c(limits) == 180);

    limits.min_extrude_temp_celsius = 0.0;
    CHECK(extrusion_floor_c(limits) == 0);
}

TEST_CASE("Temperature Utils: floor and ceiling are the named extruder's own",
          "[temp_utils][safety]") {
    SafetyLimits limits;
    limits.min_extrude_temp_celsius = 170.0;
    limits.set_max_temp_for("heater_bed", 120.0);
    REQUIRE(limits.max_temperature_celsius > 290.0);
    const int global_max = static_cast<int>(limits.max_temperature_celsius);
    // Before the extruder section is read, the global ceiling and not another heater's.
    CHECK(nozzle_max_temp_c(limits) == global_max);

    limits.set_min_extrude_temp_for("extruder", 170.0);
    limits.set_max_temp_for("extruder", 280.0);
    limits.set_min_extrude_temp_for("extruder1", 200.5);
    limits.set_max_temp_for("extruder1", 250.5);
    const struct {
        const char* extruder; ///< nullptr: none named, so the primary one
        int floor, ceiling;
    } rows[] = {
        {nullptr, 170, 280},
        // The floor rounds up and the ceiling down, so neither is ever overstepped.
        {"extruder1", 201, 250},
        {"extruder2", 170, global_max}, // never read
    };
    for (const auto& row : rows) {
        CAPTURE(row.extruder ? row.extruder : "primary");
        CHECK((row.extruder ? extrusion_floor_c(limits, row.extruder)
                            : extrusion_floor_c(limits)) == row.floor);
        CHECK((row.extruder ? nozzle_max_temp_c(limits, row.extruder)
                            : nozzle_max_temp_c(limits)) == row.ceiling);
    }
}
