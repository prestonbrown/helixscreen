// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_fan_tachometers.cpp
 * @brief Which fan a separate tachometer module's slot measures.
 *
 * The settings below are the [fan_feedback] and fan sections of Creality's
 * shipped configs (K2_Series_Klipper config/F008*, K1_Series_Klipper
 * config/K1C_*), in the shape Klipper's configfile.settings reports them.
 */

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "fan_tachometers.h"
#include "printer_fan_state.h"
#include "printer_state.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;
using helix::fan_tach::TachMap;

namespace {

json k2_plus_settings() {
    return {
        {"fan_feedback",
         {{"fan0_pin", json::array({"PC6"})},
          {"fan1_pin", "nozzle_mcu:PA12"},
          {"fan2_pin", "nozzle_mcu:PC13"}}},
        {"heater_fan hotend_fan", {{"pin", "multi_pin:heater_fans"}, {"heater", {"extruder"}}}},
        {"heater_fan chamber_fan", {{"pin", "!PB14"}, {"heater", {"chamber_heater"}}}},
        {"heater_generic chamber_heater", {{"heater_pin", "PC12"}}},
        {"output_pin fan0", {{"pin", "!nozzle_mcu:PB15"}}},
        {"output_pin fan1", {{"pin", "PA0"}}},
        {"output_pin fan2", {{"pin", "multi_pin:heater_fan2"}}},
        {"temperature_fan chamber_fan", {{"pin", "PA0"}}},
    };
}

json k1c_settings() {
    return {
        {"fan_feedback", {{"fan0_pin", "nozzle_mcu:PB4"}, {"fan1_pin", "PC6"}}},
        {"heater_fan hotend_fan", {{"pin", "multi_pin:heater_fans"}, {"heater", {"extruder"}}}},
        {"output_pin fan0", {{"pin", "!nozzle_mcu: PB8"}}},
        {"output_pin fan1", {{"pin", "PC0"}}},
        {"output_pin fan2", {{"pin", "PB1"}}},
        {"temperature_fan chamber_fan", {{"pin", "PC0"}}},
    };
}

std::optional<std::string> fan_for(const TachMap& map, const std::string& field) {
    auto it = std::find_if(map.begin(), map.end(), [&](const auto& s) { return s.field == field; });
    if (it == map.end())
        return std::nullopt;
    return it->fan;
}

} // namespace

TEST_CASE("Fan tachometers: the config shape decides which fan each slot measures",
          "[fan][fan_feedback][fan_tach]") {
    auto with = [](json s, const char* key, json value) {
        s[key] = std::move(value);
        return s;
    };
    auto without = [](json s, const char* key) {
        s.erase(key);
        return s;
    };
    json k1_third_pin = k1c_settings();
    // Creality's K1 module reports PB4 and PC6 as fan0/fan1 and drops the third pin;
    // the K2 slots would put the backplane fan's RPM on the hotend fan.
    k1_third_pin["fan_feedback"]["fan2_pin"] = "nozzle_mcu:PB3";
    json k1_blank_third = k1c_settings();
    k1_blank_third["fan_feedback"]["fan2_pin"] = " ";

    struct Row {
        const char* name;
        json settings;
        size_t size;
        // "" means the field is not mapped.
        std::vector<std::pair<const char*, std::string>> fields;
    };
    const std::vector<Row> rows = {
        {"K2 fixed slots",
         k2_plus_settings(),
         3,
         {{"fan2_speed", "output_pin fan0"},
          {"fan1_speed", "heater_fan hotend_fan"},
          {"fan0_speed", "heater_fan chamber_fan"},
          {"fan3_speed", ""},
          {"fan4_speed", ""}}},
        {"K1 throat fan, backplane left alone",
         k1c_settings(),
         1,
         {{"fan0_speed", "heater_fan hotend_fan"}, {"fan1_speed", ""}}},
        // The first configured pin reports as fan0_speed whatever its option index.
        {"K1 model-fan tach",
         with(k1c_settings(), "fan_feedback", {{"fan1_pin", "^nozzle_mcu: PB3"}}),
         1,
         {{"fan0_speed", "output_pin fan0"}}},
        {"K1 with a third tach pin", k1_third_pin, 0, {}},
        {"blank fan2_pin leaves the K1 layout",
         k1_blank_third,
         1,
         {{"fan0_speed", "heater_fan hotend_fan"}}},
        {"blank K1 slot does not shift later pins",
         with(k1c_settings(), "fan_feedback",
              {{"fan0_pin", ""}, {"fan1_pin", "nozzle_mcu:PB4"}, {"fan3_pin", "PC6"}}),
         1,
         {{"fan0_speed", "heater_fan hotend_fan"}, {"fan1_speed", ""}}},
        {"two candidates for one slot",
         with(k2_plus_settings(), "heater_fan aux", {{"pin", "PA1"}, {"heater", {"extruder"}}}),
         2,
         {{"fan1_speed", ""}, {"fan2_speed", "output_pin fan0"}}},
        {"no fan_feedback section", {{"heater_fan hotend_fan", json::object()}}, 0, {}},
        {"K2 without a chamber heater fan",
         without(k2_plus_settings(), "heater_fan chamber_fan"),
         2,
         {{"fan0_speed", ""}, {"fan2_speed", "output_pin fan0"}}},
        {"part fan falls back to [fan]",
         with(without(k2_plus_settings(), "output_pin fan0"), "fan", {{"pin", "PB15"}}),
         3,
         {{"fan2_speed", "fan"}}},
        {"settings not an object", json(), 0, {}},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        const TachMap map = fan_tach::map_from_config(row.settings);
        CHECK(map.size() == row.size);
        for (const auto& [field, fan] : row.fields) {
            INFO(field);
            CHECK(fan_for(map, field).value_or("") == fan);
        }
        for (const auto& src : map) {
            CHECK(src.object == "fan_feedback");
            CHECK(src.fan != "output_pin fan2");
        }
    }
}

TEST_CASE("Fan tachometers: readings follow the map", "[fan][fan_feedback][fan_tach]") {
    const TachMap map = fan_tach::map_from_config(k2_plus_settings());

    SECTION("numeric fields read, rounded") {
        auto r = fan_tach::readings(
            map,
            {{"fan_feedback", {{"fan0_speed", 0}, {"fan2_speed", 6857.6}, {"fan3_speed", 9}}}});
        REQUIRE(r.size() == 2);
        CHECK(std::find(r.begin(), r.end(), std::make_pair(std::string("output_pin fan0"), 6858)) !=
              r.end());
        CHECK(std::find(r.begin(), r.end(),
                        std::make_pair(std::string("heater_fan chamber_fan"), 0)) != r.end());
    }
    SECTION("absent or non-numeric fields yield nothing") {
        CHECK(fan_tach::readings(map, {{"fan_feedback", {{"fan2_speed", nullptr}}}}).empty());
        CHECK(fan_tach::readings(map, {{"fan", {{"speed", 0.5}}}}).empty());
    }
}

TEST_CASE("Fan tachometers: K2 Plus part fan RPM lands on the part fan (#2071)",
          "[fan][fan_feedback][fan_tach][rpm]") {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto& fs = state.fan_state();
    fs.init_fans({"output_pin fan0", "output_pin fan1", "output_pin fan2", "heater_fan hotend_fan",
                  "heater_fan chamber_fan", "fan_generic aux"});
    fs.set_tachometers(fan_tach::map_from_config(k2_plus_settings()));

    // Measured on a K2 Plus: part fan only, at 46%.
    state.update_from_status({{"output_pin fan0", {{"value", 0.459}}},
                              {"fan_feedback",
                               {{"fan0_speed", 0},
                                {"fan1_speed", 0},
                                {"fan2_speed", 6857},
                                {"fan3_speed", 0},
                                {"fan4_speed", 0}}}});

    auto rpm_of = [&](const std::string& name) -> std::optional<int> {
        for (const auto& f : fs.get_fans())
            if (f.object_name == name)
                return f.rpm;
        FAIL("no fan " << name);
        return std::nullopt;
    };
    CHECK(rpm_of("output_pin fan0") == std::optional<int>(6857));
    CHECK_FALSE(rpm_of("output_pin fan1"));
    CHECK_FALSE(rpm_of("output_pin fan2"));
    CHECK(rpm_of("heater_fan hotend_fan") == std::optional<int>(0));
    CHECK(rpm_of("heater_fan chamber_fan") == std::optional<int>(0));

    // A fan's own null rpm clears it, unless a tachometer elsewhere measures that fan.
    state.update_from_status({{"fan_generic aux", {{"rpm", 1200}}}});
    REQUIRE(rpm_of("fan_generic aux") == std::optional<int>(1200));
    state.update_from_status(
        {{"fan_generic aux", {{"rpm", nullptr}}}, {"heater_fan hotend_fan", {{"rpm", nullptr}}}});
    CHECK_FALSE(rpm_of("fan_generic aux"));
    CHECK(rpm_of("heater_fan hotend_fan") == std::optional<int>(0));

    SECTION("without a tachometer map nothing is mapped") {
        PrinterStateTestAccess::reset(state);
        state.init_subjects(false);
        state.fan_state().init_fans({"output_pin fan0", "output_pin fan2"});
        state.update_from_status({{"fan_feedback", {{"fan0_speed", 16000}, {"fan2_speed", 6857}}}});
        for (const auto& f : state.fan_state().get_fans())
            CHECK_FALSE(f.rpm.has_value());
    }
}
