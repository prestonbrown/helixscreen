// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_temperature_utils.h"

#include "../../include/heater_limits.h"
#include "../../include/moonraker_client_mock.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/log_capture.h"
#include "chamber_heater_assignment.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "temperature_sensor_manager.h"
#include "unit_conversions_json.h"

#include <array>
#include <cstdio>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using helix::temperature_rules::build_heater_gcode;
using helix::temperature_rules::build_heater_off_gcode;

// A 60°C chamber must not offer 80°C on the keypad, nor a preset above its ceiling.
// A configured max <= 0 means "not yet read from config".
TEST_CASE("the configured max clamps the keypad and hides presets above it", "[chamber][limits]") {
    struct Row {
        int preset;
        int configured_max;
        float effective_max; // with a panel default of 80
        bool visible;
    };
    const Row rows[] = {
        {40, 60, 60.0f, true}, {60, 80, 80.0f, true}, {60, 50, 50.0f, false}, {50, 50, 50.0f, true},
        {0, 50, 50.0f, true},  {80, 0, 80.0f, true},  {80, -1, 80.0f, true},
    };
    for (const auto& row : rows) {
        CAPTURE(row.preset, row.configured_max);
        CHECK(helix::heater_effective_max_deg(80.0f, row.configured_max) == row.effective_max);
        CHECK(helix::heater_preset_visible(row.preset, row.configured_max) == row.visible);
    }
}

// apply_chamber_sensor_override moves the CHAMBER role to a reported name, clears it for "",
// and leaves the name-derived roles standing for a name the printer does not report.
TEST_CASE("apply_chamber_sensor_override moves the chamber role", "[chamber][role][override]") {
    using helix::sensors::TemperatureSensorRole;
    const char* const named = "temperature_sensor chamber";
    const char* const fan = "temperature_fan chamber_exhaust_fans";
    const char* const absent = "temperature_sensor chamber_temp";
    struct Row {
        std::vector<std::string> objects;
        const char* before; // the CHAMBER sensor after discovery; empty: none
        const char* override_name;
        const char* after;
        bool absent_name;
    };
    const Row rows[] = {
        {{absent, "temperature_sensor enclosure_bme"},
         absent,
         "temperature_sensor enclosure_bme",
         "temperature_sensor enclosure_bme",
         false},
        {{named}, named, "", "", false},
        // The auto-categorizer does not match "cavity".
        {{"temperature_sensor cavity"},
         "",
         "temperature_sensor cavity",
         "temperature_sensor cavity",
         false},
        {{named}, named, named, named, false},
        {{fan}, fan, absent, fan, true},
        {{}, "", absent, "", true},
    };
    const Row row = rows[GENERATE(range(0, 6))];
    CAPTURE(row.objects, row.override_name);
    LVGLTestFixture fixture;
    auto& mgr = helix::sensors::TemperatureSensorManager::instance();
    mgr.init_subjects();
    std::vector<std::string> objects = row.objects;
    objects.push_back("temperature_sensor mcu_temp");
    mgr.discover(helix::test::discovery_of(objects));

    const auto check_chamber = [&mgr](const std::string& expected) {
        for (const auto& s : mgr.get_sensors_sorted()) {
            CAPTURE(s.klipper_name);
            CHECK((s.role == TemperatureSensorRole::CHAMBER) == (s.klipper_name == expected));
        }
    };
    check_chamber(row.before);
    const auto before = mgr.get_sensors_sorted();

    helix::LogCapture capture;
    mgr.apply_chamber_sensor_override(row.override_name);

    check_chamber(row.after);
    // Naming the incumbent, or a sensor nobody reports, changes no role and no order.
    if (std::string(row.before) == row.after) {
        const auto now = mgr.get_sensors_sorted();
        REQUIRE(now.size() == before.size());
        for (size_t i = 0; i < now.size(); ++i) {
            CHECK(now[i].klipper_name == before[i].klipper_name);
            CHECK(now[i].role == before[i].role);
            CHECK(now[i].priority == before[i].priority);
        }
    }
    // The absent name gets one note, at debug: the condition holds on every discovery pass.
    const auto levels = capture.levels_for("not found in discovered sensors");
    REQUIRE(levels.size() == (row.absent_name ? 1 : 0));
    if (row.absent_name) {
        CHECK(levels[0] == spdlog::level::debug);
    }
}

TEST_CASE("heater gcode by object kind, target and M141", "[chamber][gcode][m141]") {
    struct Row {
        const char* heater;
        int deci;
        bool use_m141;
        const char* expected; // nullptr: nothing to send
    };
    const char* const generic = "heater_generic chamber_heater";
    const Row rows[] = {
        {generic, 600, false, "SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET=60"},
        {"temperature_fan chamber_fan", 500, false,
         "SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=chamber_fan TARGET=50"},
        {"extruder", 2100, false, "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=210"},
        {generic, 0, false, "SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET=0"},
        {"", 450, false, nullptr},
        {generic, 600, true, "M141 S60"},
        {generic, 0, true, "M141 S0"},
    };
    char buf[128];
    for (const auto& row : rows) {
        CAPTURE(row.heater, row.deci, row.use_m141);
        const char* result =
            build_heater_gcode(row.heater, row.deci, buf, sizeof(buf), row.use_m141);
        REQUIRE((result != nullptr) == (row.expected != nullptr));
        if (result) {
            CHECK(std::string(result) == row.expected);
        }
    }
    CHECK(std::string(build_heater_off_gcode("temperature_fan chamber", buf, sizeof(buf))) ==
          "SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=chamber TARGET=0");
}

TEST_CASE("chamber_uses_m141: only the chamber heater, with an M141 that sets it",
          "[temperature][m141]") {
    using helix::temperature_rules::chamber_uses_m141;
    const char* const chamber = "heater_generic chamber_heater";
    const std::optional<bool> unknown;
    struct Row {
        const char* heater;
        const char* chamber;
        bool available;
        std::optional<bool> sets_chamber;
        bool expected;
    };
    const Row rows[] = {
        {chamber, chamber, true, unknown, true},     {chamber, chamber, false, unknown, false},
        {"extruder", chamber, true, unknown, false}, {"heater_bed", chamber, true, unknown, false},
        {"", chamber, true, unknown, false},         {chamber, "", true, unknown, false},
        {chamber, chamber, true, true, true},        {chamber, chamber, true, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.heater, row.chamber, row.available, row.sets_chamber.has_value(),
                row.sets_chamber.value_or(false));
        CHECK(chamber_uses_m141(row.heater, row.chamber, row.available, row.sets_chamber) ==
              row.expected);
    }
}

// API send chokepoint: a chamber set on an M141-capable printer routes through
// `M141 S{temp}`, while a nozzle set on the same printer still uses
// SET_HEATER_TEMPERATURE. Exercises the real MoonrakerAPI::set_temperature path
// (safety validation → chamber_uses_m141 decision → build_heater_gcode →
// execute_gcode → client.send_jsonrpc), capturing the exact script the mock
// client received.
TEST_CASE("MoonrakerAPI routes chamber sends through M141 when defined", "[api][chamber][m141]") {
    LVGLTestFixture fixture;

    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    // Default is "auto"; be explicit so a leaked override from another test
    // can't reroute the resolved chamber heater name.
    settings.set_chamber_heater_assignment("auto");
    settings.set_chamber_sensor_assignment("auto");

    helix::PrinterState state;
    state.init_subjects(false);
    // execute_gcode refuses to ship gcode unless Klipper is live.
    state.set_klippy_state_sync(helix::KlippyState::READY);

    // Resolve the chamber heater name through the real discovery path.
    helix::PrinterDiscovery discovery;
    nlohmann::json objects = {"heater_generic chamber_heater", "extruder", "heater_bed"};
    discovery.parse_objects(objects);
    state.set_hardware(discovery);
    REQUIRE(state.temperature_state().chamber_heater_name() == "heater_generic chamber_heater");

    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state);

    // Seed the process-wide macro cache so the printer "defines" M141. Seed AFTER
    // constructing the client + API: their setup (printer discovery) repopulates
    // the cache and would otherwise wipe an earlier seed.
    auto& macro_cache = helix::MacroParamCache::instance();
    // RAII cleanup so a leaked m141=true can't make unrelated chamber tests emit
    // M141 — runs even if a REQUIRE below throws (a bare end-of-body clear would
    // be skipped on assertion failure). Each Catch2 SECTION re-runs the body, so
    // the guard is reconstructed + clears per section pass.
    struct CacheReset {
        helix::MacroParamCache& cache;
        helix::SettingsManager& settings;
        ~CacheReset() {
            cache.clear();
            settings.set_chamber_heater_assignment("auto");
            settings.set_chamber_sensor_assignment("auto");
        }
    } cache_reset_guard{macro_cache, settings};

    nlohmann::json config = {
        {"gcode_macro m141",
         {{"gcode", "SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET={params.S|default(0)}"}}}};
    macro_cache.populate_from_configfile(config, {"M141"});
    REQUIRE(macro_cache.has_macro("m141"));

    SECTION("chamber heater routes through M141") {
        api.set_temperature("heater_generic chamber_heater", 60.0, nullptr, nullptr);
        REQUIRE(client.last_send_method() == "printer.gcode.script");
        REQUIRE(client.last_send_script().find("M141 S60") != std::string::npos);
        REQUIRE(client.last_send_script().find("SET_HEATER_TEMPERATURE") == std::string::npos);
    }

    SECTION("an M141 that only drives a fan leaves the heater to SET_HEATER_TEMPERATURE") {
        // A Voron macro set's exhaust-fan M141, naming a fan the printer renamed.
        macro_cache.populate_from_configfile(
            {{"gcode_macro m141",
              {{"gcode", "SET_TEMPERATURE_FAN_TARGET temperature_fan=chamber "
                         "target={params.S|default(0)}"}}}},
            {"M141"});
        REQUIRE(macro_cache.has_macro("m141"));
        api.set_temperature("heater_generic chamber_heater", 60.0, nullptr, nullptr);
        REQUIRE(client.last_send_method() == "printer.gcode.script");
        CHECK(client.last_send_script().find(
                  "SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET=60") != std::string::npos);
        CHECK(client.last_send_script().find("M141") == std::string::npos);
    }

    SECTION("an M141 whose body Klipper does not expose still routes through M141") {
        macro_cache.populate_from_configfile(nlohmann::json::object(), {"M141"});
        REQUIRE(macro_cache.has_macro("m141"));
        api.set_temperature("heater_generic chamber_heater", 60.0, nullptr, nullptr);
        CHECK(client.last_send_script().find("M141 S60") != std::string::npos);
    }

    SECTION("nozzle still uses SET_HEATER_TEMPERATURE on the same printer") {
        api.set_temperature("extruder", 230.0, nullptr, nullptr);
        REQUIRE(client.last_send_method() == "printer.gcode.script");
        REQUIRE(client.last_send_script().find(
                    "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=230") != std::string::npos);
        REQUIRE(client.last_send_script().find("M141") == std::string::npos);
    }

    // Cleanup handled by cache_reset_guard (RAII) above.
}
