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

TEST_CASE("Temperature Utils: decidegrees truncate to whole degrees, or keep the decimal",
          "[temp_utils][characterization][observer][temperature]") {
    const struct {
        int deci;
        int whole;
        float exact;
    } conversions[] = {{2100, 210, 210.0f}, {2105, 210, 210.5f}, {2109, 210, 210.9f},
                       {600, 60, 60.0f},    {5, 0, 0.5f},        {0, 0, 0.0f}};
    for (const auto& row : conversions) {
        CAPTURE(row.deci);
        CHECK(deci_to_degrees(row.deci) == row.whole);
        CHECK(deci_to_degrees_f(row.deci) == Catch::Approx(row.exact));
    }
}

TEST_CASE("Temperature Utils: validate_and_clamp pulls a value into its limits",
          "[temp_utils][validate][clamp]") {
    const struct {
        int value, max, clamped;
        bool accepted;
    } rows[] = {{200, 300, 200, true}, {0, 300, 0, true},      {300, 300, 300, true},
                {-10, 300, 0, false},  {350, 300, 300, false}, {130, 120, 120, false}};
    for (const auto& row : rows) {
        CAPTURE(row.value, row.max);
        int temp = row.value;
        CHECK(validate_and_clamp(temp, 0, row.max, "Test", "current") == row.accepted);
        CHECK(temp == row.clamped);
    }
}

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

TEST_CASE("Temperature Utils: is_extrusion_safe from the minimum up", "[temp_utils][safety]") {
    const struct {
        int current, minimum;
        bool safe;
    } rows[] = {{169, 170, false}, {170, 170, true}, {171, 170, true},
                {199, 200, false}, {200, 200, true}, {0, 170, false}};
    for (const auto& row : rows) {
        CAPTURE(row.current, row.minimum);
        CHECK(is_extrusion_safe(row.current, row.minimum) == row.safe);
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

TEST_CASE("Temperature Utils: whole-degree readings, pairs and unset targets",
          "[temp_utils][format]") {
    char buf[24];
    CHECK(std::string(format_temperature(210, buf, sizeof(buf))) == "210°C");
    CHECK(std::string(format_temperature(0, buf, sizeof(buf))) == "0°C");

    const struct {
        int current, target;
        bool with_unit;
        const char* want;
    } pairs[] = {{180, 210, true, "180 / 210°C"},
                 {210, 0, true, "210 / —°C"},
                 {25, -5, true, "25 / —°C"},
                 {180, 210, false, "180 / 210"},
                 {180, 0, false, "180 / —"}};
    for (const auto& row : pairs) {
        CAPTURE(row.current, row.target, row.with_unit);
        CHECK(std::string(format_temperature_pair(row.current, row.target, buf, sizeof(buf),
                                                  row.with_unit)) == row.want);
    }

    const struct {
        int target;
        const char* want;
    } targets[] = {{245, "245°C"}, {0, "—°C"}, {-5, "—°C"}};
    for (const auto& row : targets) {
        CAPTURE(row.target);
        CHECK(std::string(format_target_or_off(row.target, buf, sizeof(buf))) == row.want);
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

TEST_CASE("Temperature Utils: displayed_deci snaps to the rendered precision",
          "[temp_utils][format]") {
    SECTION("At or above 100C the decimal is gone, so the value rounds") {
        REQUIRE(displayed_deci(2196) == 2200); // 219.6 renders "220"
        REQUIRE(displayed_deci(2229) == 2230); // 222.9 renders "223"
        REQUIRE(displayed_deci(2204) == 2200); // 220.4 renders "220"
    }

    SECTION("Rounding matches printf %.0f: half to even") {
        REQUIRE(displayed_deci(2105) == 2100); // 210.5 -> "210"
        REQUIRE(displayed_deci(2115) == 2120); // 211.5 -> "212"
    }

    SECTION("Below 100C the decimal is still shown, so the reading is untouched") {
        REQUIRE(displayed_deci(596) == 596); // 59.6 renders "59.6"
        REQUIRE(displayed_deci(999) == 999); // 99.9 renders "99.9"
        REQUIRE(displayed_deci(-105) == -105);
    }

    SECTION("Boundary: exactly 100C") {
        REQUIRE(displayed_deci(1000) == 1000);
        REQUIRE(displayed_deci(1004) == 1000); // 100.4 renders "100"
    }
}

TEST_CASE("Temperature Utils: the status word never contradicts the number shown",
          "[temp_utils][heater_display]") {
    // 222.9 with a 220 target renders as "223". Classifying the truncated 222
    // would put a green "Ready" next to a card reading 223 / 220.
    SECTION("Above the band: the rounded reading is what gets classified") {
        auto result = heater_display(2229, 2200);
        REQUIRE(result.temp == "223 / 220°C");
        REQUIRE(result.state == HeatState::Cooling);
    }

    SECTION("Just under target: the number reads as the target and so does the state") {
        auto result = heater_display(2196, 2200);
        REQUIRE(result.temp == "220 / 220°C");
        REQUIRE(result.state == HeatState::AtTemp);
    }

    // The invariant behind both cases: whenever the current and target render as
    // the same number, the heater cannot claim to be moving toward it.
    SECTION("A reading that displays as the target is never Heating or Cooling") {
        constexpr int target_deci = 2200;
        char cur_buf[16];
        char tgt_buf[16];
        format_temp_number(deci_to_degrees_f(target_deci), tgt_buf, sizeof(tgt_buf));
        for (int deci = target_deci - 60; deci <= target_deci + 60; ++deci) {
            format_temp_number(deci_to_degrees_f(deci), cur_buf, sizeof(cur_buf));
            if (std::string(cur_buf) != std::string(tgt_buf)) {
                continue;
            }
            INFO("current decidegrees " << deci << " renders as " << cur_buf);
            auto result = heater_display(deci, target_deci);
            REQUIRE(result.state == HeatState::AtTemp);
        }
    }
}

TEST_CASE("heater_display: the pair only while a target is commanded",
          "[temp_utils][heater_display]") {
    // A cooling nozzle with its heater off must not read "180 / 0°C", which looks
    // like a command to crash-cool it. 0.1°C is still a commanded target.
    const struct {
        int current_deci, target_deci;
        const char* temp;
        bool off;
    } rows[] = {{250, 0, "25°C", true},
                {1800, 0, "180°C", true},
                {250, -10, "25°C", true},
                {250, 1, "25 / 0°C", false},
                {2100, 2200, "210 / 220°C", false}};
    for (const auto& row : rows) {
        CAPTURE(row.current_deci, row.target_deci);
        const auto r = heater_display(row.current_deci, row.target_deci);
        CHECK(r.temp == row.temp);
        CHECK((r.state == HeatState::Off) == row.off);
        if (row.off) {
            CHECK(r.pct == 0);
        }
    }
}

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

// SafetyLimits in whole degrees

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
