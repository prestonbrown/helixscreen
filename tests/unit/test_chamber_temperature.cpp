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

using helix::Capability;
using helix::PrinterCapabilitiesState;
using helix::PrinterDiscovery;
using helix::PrinterTemperatureState;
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

// PrinterCapabilitiesState sets chamber sensor capability
TEST_CASE("PrinterCapabilitiesState sets chamber sensor capability", "[capabilities][chamber]") {
    LVGLTestFixture fixture;

    PrinterCapabilitiesState caps;
    caps.init_subjects(false);

    // Verify initial state before set_hardware()
    REQUIRE(lv_subject_get_int(caps.subject(Capability::HasChamberSensor)) == 0);

    PrinterDiscovery hardware;
    nlohmann::json objects = {"temperature_sensor chamber"};
    hardware.parse_objects(objects);

    CapabilityOverrides overrides;
    caps.set_hardware(hardware, overrides);

    REQUIRE(lv_subject_get_int(caps.subject(Capability::HasChamberSensor)) == 1);
}

// A chamber heater measures its own chamber, so it owns the reading and no
// probe holds the sensor role beside it. A thermal-protection thermistor that
// tracks the bed cannot then take turns writing chamber_temp_ on the partial
// frames where only it ticked (prestonbrown/helixscreen#947).
TEST_CASE("an auto-resolved chamber reads only from its heater",
          "[temperature][chamber][issue947]") {
    LVGLTestFixture fixture;

    PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array(
        {"heater_generic chamber", "temperature_sensor Chamber_Thermal_Protection_Sensor"});
    discovery.parse_objects(objects);
    REQUIRE(discovery.chamber_heater_name() == "heater_generic chamber");
    REQUIRE(discovery.chamber_sensor_name().empty());

    PrinterTemperatureState temp_state;
    temp_state.init_subjects(false);
    temp_state.set_chamber_heater_name(discovery.chamber_heater_name());
    temp_state.set_chamber_sensor_name(discovery.chamber_sensor_name());

    nlohmann::json heater_update = {
        {"heater_generic chamber", {{"temperature", 27.2}, {"target", 65.0}}}};
    temp_state.update_from_status(heater_update);
    REQUIRE(lv_subject_get_int(temp_state.get_chamber_temp_subject()) == 272);
    REQUIRE(lv_subject_get_int(temp_state.get_chamber_target_subject()) == 650);

    // The thermistor climbs with the bed and ticks on its own frame.
    nlohmann::json sensor_only_update = {
        {"temperature_sensor Chamber_Thermal_Protection_Sensor", {{"temperature", 70.0}}}};
    temp_state.update_from_status(sensor_only_update);

    REQUIRE(lv_subject_get_int(temp_state.get_chamber_temp_subject()) == 272);
    REQUIRE(lv_subject_get_int(temp_state.get_chamber_target_subject()) == 650);
}

// An assignment naming something other than the heater is a deliberate choice
// of probe, so it supplies the reading. The heater still owns the target.
TEST_CASE("an assigned chamber sensor outranks the heater for the reading",
          "[temperature][chamber]") {
    LVGLTestFixture fixture;

    PrinterTemperatureState temp_state;
    temp_state.init_subjects(false);
    temp_state.set_chamber_heater_name("heater_generic panda_breath");
    temp_state.set_chamber_sensor_name("temperature_sensor cavity");

    nlohmann::json status = {
        {"heater_generic panda_breath", {{"temperature", 55.0}, {"target", 60.0}}},
        {"temperature_sensor cavity", {{"temperature", 48.6}}}};
    temp_state.update_from_status(status);

    CHECK(lv_subject_get_int(temp_state.get_chamber_temp_subject()) == 486);
    CHECK(lv_subject_get_int(temp_state.get_chamber_target_subject()) == 600);

    // A frame carrying only the heater moves the target, never the reading.
    nlohmann::json heater_only = {
        {"heater_generic panda_breath", {{"temperature", 57.0}, {"target", 45.0}}}};
    temp_state.update_from_status(heater_only);

    CHECK(lv_subject_get_int(temp_state.get_chamber_temp_subject()) == 486);
    CHECK(lv_subject_get_int(temp_state.get_chamber_target_subject()) == 450);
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

// Full round trip: setting → override → temperature update
TEST_CASE("Chamber assignment full round trip", "[chamber][integration]") {
    LVGLTestFixture fixture;

    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();

    PrinterTemperatureState temp_state;
    temp_state.init_subjects(false);

    PrinterDiscovery discovery;
    nlohmann::json objects = {"temperature_sensor mcu_temp", "temperature_sensor external_bme",
                              "heater_generic custom_heater", "extruder", "heater_bed"};
    discovery.parse_objects(objects);

    // Names don't match any chamber keyword (chamber/cavity/enclosure/box) — auto-detect finds
    // nothing
    REQUIRE_FALSE(discovery.has_chamber_sensor());
    REQUIRE_FALSE(discovery.has_chamber_heater());

    // User manually assigns
    settings.set_chamber_sensor_assignment("temperature_sensor external_bme");
    settings.set_chamber_heater_assignment("heater_generic custom_heater");

    // Resolve as PrinterState::set_hardware does
    const std::string sensor =
        helix::chamber::resolve_sensor(settings.get_chamber_sensor_assignment(), discovery);
    const std::string heater =
        helix::chamber::resolve_heater(settings.get_chamber_heater_assignment(), discovery);

    temp_state.set_chamber_sensor_name(sensor);
    temp_state.set_chamber_heater_name(heater);

    // Verify heater temp + target work
    nlohmann::json status = {
        {"heater_generic custom_heater", {{"temperature", 55.2}, {"target", 60.0}}},
        {"temperature_sensor external_bme", {{"temperature", 48.1}}}};
    temp_state.update_from_status(status);

    // Both were assigned by hand, so the named sensor supplies the reading
    // and the named heater supplies the target.
    REQUIRE(lv_subject_get_int(temp_state.get_chamber_temp_subject()) == 481);
    REQUIRE(lv_subject_get_int(temp_state.get_chamber_target_subject()) == 600);

    // Clean up
    settings.set_chamber_sensor_assignment("auto");
    settings.set_chamber_heater_assignment("auto");
}

TEST_CASE("PrinterDiscovery picks the chamber heater, cooling fan and sensor",
          "[discovery][chamber][m141]") {
    struct Row {
        std::vector<std::string> objects;
        const char* heater;
        const char* object_name;
        const char* cooling_fan;
        const char* sensor;
    };
    const Row rows[] = {
        {{"temperature_sensor chamber"}, "", "", "", "temperature_sensor chamber"},
        {{"temperature_sensor mcu_temp"}, "", "", "", ""},
        {{"heater_generic chamber"}, "heater_generic chamber", "chamber", "", ""},
        {{"heater_generic chamber_heater"},
         "heater_generic chamber_heater",
         "chamber_heater",
         "",
         ""},
        {{"heater_generic CHAMBER"}, "heater_generic CHAMBER", "CHAMBER", "", ""},
        {{"temperature_fan chamber"},
         "temperature_fan chamber",
         "chamber",
         "temperature_fan chamber",
         ""},
        {{"temperature_fan chamber_fan"},
         "temperature_fan chamber_fan",
         "chamber_fan",
         "temperature_fan chamber_fan",
         ""},
        // A settable heater takes the heater role; the fan M141 parks cooling on stays known.
        {{"heater_generic chamber_heater", "temperature_fan chamber_fan"},
         "heater_generic chamber_heater",
         "chamber_heater",
         "temperature_fan chamber_fan",
         ""},
        // A chamber heater is the chamber reading, so no probe holds the sensor role.
        {{"heater_generic chamber", "temperature_sensor chamber_temp"},
         "heater_generic chamber",
         "chamber",
         "",
         ""},
    };
    PrinterDiscovery discovery;
    for (const auto& row : rows) {
        CAPTURE(row.objects);
        // One object reused, so each row also has to drop what the last one found.
        discovery.clear();
        auto objects = row.objects;
        objects.insert(objects.end(), {"extruder", "heater_bed"});
        discovery.parse_objects(nlohmann::json(objects));

        CHECK(discovery.has_chamber_heater() == (*row.heater != '\0'));
        CHECK(discovery.chamber_heater_name() == row.heater);
        CHECK(discovery.chamber_heater_object_name() == row.object_name);
        CHECK(discovery.chamber_cooling_fan_name() == row.cooling_fan);
        CHECK(discovery.has_chamber_sensor() == (*row.sensor != '\0'));
        CHECK(discovery.chamber_sensor_name() == row.sensor);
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

// Resting-aware chamber mode + effective target. `M141 S0` ("Off") resets the
// cooling fan to its CONFIGURED RESTING target (35°C on the K2) with the heater
// at 0, and a deliberate set that HAPPENS to equal the resting target produces
// byte-identical Klipper state. Both surface as Resting: the target number is
// displayed (the fan genuinely enforces it) while the auto glyph, not the
// Maintaining check, marks it standing behavior rather than a deliberate set.
TEST_CASE("chamber mode + effective target treat the cooling-fan resting target as Resting",
          "[temperature][m141]") {
    LVGLTestFixture fixture;

    helix::PrinterTemperatureState ts;
    ts.init_subjects(false);
    ts.set_chamber_heater_name("heater_generic chamber_heater");
    ts.set_chamber_cooling_fan_name("temperature_fan chamber_fan");

    // Before the config is read the resting target is 0, and any fan target is Maintaining.
    ts.update_from_status({{"heater_generic chamber_heater", {{"target", 0.0}}},
                           {"temperature_fan chamber_fan", {{"target", 35.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 350);
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Maintaining);

    ts.set_chamber_fan_resting(350); // 35°C ×10 (resting value from config)

    // Resting: M141 S0 (or a deliberate S35) → heater 0, fan at resting 35
    ts.update_from_status({{"heater_generic chamber_heater", {{"target", 0.0}}},
                           {"temperature_fan chamber_fan", {{"target", 35.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 350);
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Resting);

    // Maintaining: deliberate 30 (≠ resting) → Maintaining, effective 300
    ts.update_from_status({{"temperature_fan chamber_fan", {{"target", 30.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 300);
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Maintaining);

    // Heating: heater 60 wins → Heating, effective 600
    ts.update_from_status({{"heater_generic chamber_heater", {{"target", 60.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 600);
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Heating);

    // Off: only when nothing holds a target at all (fan absent/0)
    ts.update_from_status({{"heater_generic chamber_heater", {{"target", 0.0}}},
                           {"temperature_fan chamber_fan", {{"target", 0.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 0);
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Off);
}

// K1C single-object chamber: with no heater_generic, the chamber-named temperature_fan fills both
// the heater slot and the cooling-fan role. Its status carries the thermostat `target` even at
// speed 0, which is compared with the resting target and never read as Heating.
TEST_CASE("K1C chamber temperature_fan in the heater slot: idle is Resting, a set is Maintaining",
          "[temperature][chamber][k1c]") {
    LVGLTestFixture fixture;

    helix::PrinterTemperatureState ts;
    ts.init_subjects(false);
    ts.set_chamber_heater_name("temperature_fan chamber_fan");
    ts.set_chamber_cooling_fan_name("temperature_fan chamber_fan");
    ts.set_chamber_fan_resting(400); // 40C x10, the scraped configfile target_temp

    ts.update_from_status(
        {{"temperature_fan chamber_fan", {{"temperature", 30.3}, {"target", 40.0}}}});
    // Temperature still ingests from the heater-slot object.
    REQUIRE(lv_subject_get_int(ts.get_chamber_temp_subject()) == 303);
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Resting);
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 400);

    // After `M141 S35`.
    ts.update_from_status({{"temperature_fan chamber_fan", {{"target", 35.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_mode_subject()) == helix::ChamberMode::Maintaining);
    REQUIRE(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 350);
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

// The chamber status classifies against the EFFECTIVE target with the chamber mode in hand: in
// Maintaining that is the cooling-fan ceiling while the raw heater target reads 0.
TEST_CASE("chamber status and duty follow effective target, power and mode",
          "[chamber][controls][status][temperature][power]") {
    using helix::ChamberMode;
    using helix::ui::temperature::classify_heater_status;
    using H = helix::ui::temperature::HeaterStatusState;
    struct Row {
        int current, target, power;
        ChamberMode mode;
        H state;
        const char* duty;
    };
    const Row rows[] = {
        // The raw heater target says nothing is happening; the effective one says held.
        {370, 0, 0, ChamberMode::Heating, H::None, ""},
        {370, 360, 0, ChamberMode::Maintaining, H::Ready, ""},
        // Climbing toward a ceiling is holding work, never the flame.
        {265, 360, 0, ChamberMode::Maintaining, H::Ready, ""},
        {265, 360, 0, ChamberMode::Heating, H::Heating, ""},
        {0, 0, 0, ChamberMode::Off, H::None, ""},
        {250, 0, 0, ChamberMode::Off, H::None, ""},
        // A heater drawing nothing carries no number.
        {1980, 2000, -1, ChamberMode::Heating, H::Ready, ""},
        {1980, 2000, 4, ChamberMode::Heating, H::Ready, "4%"},
        {350, 600, 100, ChamberMode::Heating, H::Heating, "100%"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.current, row.target, row.power, int(row.mode));
        const auto status = classify_heater_status(row.current, row.target, row.power, row.mode);
        CHECK(status.state == row.state);
        CHECK(status.duty == row.duty);
    }
    // Full power short of target reads differently from a trickle holding it.
    CHECK(classify_heater_status(550, 600, 100).duty != classify_heater_status(550, 600, 5).duty);
}
