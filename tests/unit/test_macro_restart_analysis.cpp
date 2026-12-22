// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which macros restart or halt Klipper's host through the macros they call, as read from
// configfile.settings, and what a dropped rpc means for each.

#include "macro_executor.h"
#include "moonraker_error.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// Klipper lowercases section names in configfile.settings.
json macro_section(const char* lower_name, const char* gcode) {
    json section = json::object();
    section[std::string("gcode_macro ") + lower_name] = json{{"gcode", gcode}};
    return section;
}

json merge(std::initializer_list<json> parts) {
    json out = json::object();
    for (const auto& p : parts) {
        for (const auto& [k, v] : p.items()) {
            out[k] = v;
        }
    }
    return out;
}

/// ZMOD's chain: bed level -> _SAVE_CONFIG wrapper -> SAVE_CONFIG. The SAVE_CONFIG section is its
/// rename_existing override, whose body only calls the renamed builtin.
json zmod_bed_level_config() {
    return merge({
        macro_section("auto_full_bed_level", "    _FULL_BED_LEVEL EXTRUDER_TEMP={extruder_temp}\n"
                                             "\n"
                                             "    # Turn the heat off\n"
                                             "    _STOP\n"
                                             "    _SAVE_CONFIG\n"),
        macro_section("_save_config",
                      "    {% set znew = printer.save_variables.variables['new_save_config']|"
                      "default(0)|int %}\n"
                      "    {% if znew == 1 %}\n"
                      "        NEW_SAVE_CONFIG\n"
                      "    {% else %}\n"
                      "        SAVE_CONFIG\n"
                      "    {% endif %}\n"),
        macro_section("save_config", "    M400\n"
                                     "    RESPOND PREFIX=\"info\" MSG=\"SAVE_CONFIG...\"\n"
                                     "    _ORIG_SAVE_CONFIG\n"),
        macro_section("_full_bed_level", "    BED_MESH_CLEAR FROM=_FULL_BED_LEVEL\n"
                                         "    _BED_MESH_CALIBRATE PROFILE=\"auto\"\n"),
        macro_section("_stop", "    TURN_OFF_HEATERS\n    M107\n"),
    });
}

} // namespace

TEST_CASE("Macro reaching a host restart through a wrapper is flagged", "[macro][restart]") {
    auto flagged = analyze_host_restarting_macros(zmod_bed_level_config());

    // Two levels down, and the wrapper itself.
    CHECK(flagged.count("AUTO_FULL_BED_LEVEL") == 1);
    CHECK(flagged.count("_SAVE_CONFIG") == 1);

    // Neither of these reaches a restart: _FULL_BED_LEVEL probes and returns,
    // _STOP kills the heaters. Flagging the whole config would make the
    // confirmation meaningless.
    CHECK(flagged.count("_FULL_BED_LEVEL") == 0);
    CHECK(flagged.count("_STOP") == 0);
}

TEST_CASE("A restart command counts only where it is called", "[macro][restart]") {
    struct Row {
        const char* body;
        bool restarts;
    };
    const Row rows[] = {
        {"    {% if params.SAVE|default(0)|int %} SAVE_CONFIG {% endif %}\n", true},
        {"    RESPOND PREFIX=\"info\" MSG=\"SAVE_CONFIG...\"\n"
         "    RESPOND MSG=\"run FIRMWARE_RESTART afterwards\"\n",
         false},
        {"    # SAVE_CONFIG\n    ; RESTART\n    M400\n", false},
    };
    for (const auto& row : rows) {
        INFO(row.body);
        CHECK(analyze_host_restarting_macros(macro_section("m", row.body)).count("M") ==
              (row.restarts ? 1u : 0u));
    }
}

TEST_CASE("A macro cycle terminates and still propagates", "[macro][restart]") {
    // Mutual recursion is legal in Klipper config (it only fails at runtime),
    // so the fixpoint loop must not depend on the graph being acyclic.
    auto flagged = analyze_host_restarting_macros(merge({
        macro_section("ping", "    PONG\n"),
        macro_section("pong", "    PING\n    DEEP_SAVE\n"),
        macro_section("deep_save", "    SAVE_CONFIG\n"),
    }));
    CHECK(flagged.count("DEEP_SAVE") == 1);
    CHECK(flagged.count("PONG") == 1);
    CHECK(flagged.count("PING") == 1);
}

TEST_CASE("Malformed configfile.settings yields nothing", "[macro][restart]") {
    CHECK(analyze_host_restarting_macros(json::array()).empty());
    CHECK(analyze_host_restarting_macros(json(nullptr)).empty());
    CHECK(analyze_host_restarting_macros(json{{"gcode_macro broken", {{"gcode", 42}}}}).empty());
    CHECK(analyze_host_restarting_macros(json{{"bed_mesh", {{"speed", 120}}}}).empty());
}

TEST_CASE("PrinterDiscovery answers the restart question case-insensitively", "[macro][restart]") {
    PrinterDiscovery hw;
    CHECK_FALSE(hw.macro_restarts_host("AUTO_FULL_BED_LEVEL"));

    hw.set_host_restarting_macros(analyze_host_restarting_macros(zmod_bed_level_config()));

    CHECK(hw.macro_restarts_host("AUTO_FULL_BED_LEVEL"));
    CHECK(hw.macro_restarts_host("auto_full_bed_level"));
    CHECK_FALSE(hw.macro_restarts_host("PRINT_START"));
}

TEST_CASE("The confirmation gate covers both literal names and wrappers", "[macro][restart]") {
    PrinterDiscovery hw;

    // Literal names hold with nothing discovered at all.
    CHECK(is_dangerous_macro("SAVE_CONFIG", hw));
    CHECK(is_dangerous_macro("emergency_stop", hw));
    CHECK_FALSE(is_dangerous_macro("AUTO_FULL_BED_LEVEL", hw));

    hw.set_host_restarting_macros(analyze_host_restarting_macros(zmod_bed_level_config()));

    // THE GATE: the shipped "Bed Level" button now asks first.
    CHECK(is_dangerous_macro("AUTO_FULL_BED_LEVEL", hw));
    CHECK_FALSE(is_dangerous_macro("PRINT_START", hw));
}

// Klipper's SAVE_CONFIG restarts the host without acking, so Moonraker fails the pending script
// with 503 "Klippy Disconnected" (#1345). Klipper's own rejections arrive on the same channel.

namespace {

MoonrakerError klippy_disconnect_error() {
    // Exactly what the mock produces for SAVE_CONFIG, which is modelled on what
    // Moonraker sends: a JSON-RPC error carrying Moonraker's own wording.
    return MoonrakerError::json_rpc_error("printer.gcode.script", "Klippy Disconnected");
}

MoonrakerError klipper_rejection(const char* what) {
    return MoonrakerError::json_rpc_error("printer.gcode.script", what);
}

} // namespace

TEST_CASE("A dropped rpc is absorbed only when the macro takes the host down",
          "[macro][restart][halt][1345]") {
    using Effect = MacroHostEffect;
    using Report = MacroFailureReport;
    MoonrakerError lost;
    lost.type = MoonrakerErrorType::CONNECTION_LOST;
    lost.message = "WebSocket closed";
    const auto timed_out = MoonrakerError::timeout("printer.gcode.script", 300000);
    // Moonraker's status for the disconnect, so a reworded message still reads as one.
    MoonrakerError unavailable = klipper_rejection("Service Unavailable");
    unavailable.code = 503;

    struct Row {
        const char* name;
        Effect effect;
        MoonrakerError error;
        Report report;
    };
    const Row rows[] = {
        {"restart, disconnect", Effect::Restarts, klippy_disconnect_error(),
         Report::ExpectedRestart},
        {"halt, disconnect", Effect::Halts, klippy_disconnect_error(), Report::ExpectedHalt},
        {"plain, disconnect", Effect::None, klippy_disconnect_error(), Report::Error},
        {"halt, timeout", Effect::Halts, timed_out, Report::ExpectedHalt},
        {"restart, socket lost", Effect::Restarts, lost, Report::ExpectedRestart},
        {"restart, timeout", Effect::Restarts, timed_out, Report::ExpectedRestart},
        {"restart, not ready", Effect::Restarts,
         MoonrakerError::not_ready("printer.gcode.script", "Klipper is halted"),
         Report::ExpectedRestart},
        {"plain, socket lost", Effect::None, lost, Report::Error},
        {"plain, timeout", Effect::None, timed_out, Report::Error},
        {"restart, 503", Effect::Restarts, unavailable, Report::ExpectedRestart},
        {"restart, lower case", Effect::Restarts, klipper_rejection("klippy disconnected"),
         Report::ExpectedRestart},
        {"restart, other phrasing", Effect::Restarts, klipper_rejection("Klippy has disconnected"),
         Report::ExpectedRestart},
        // "klippy" alone appears in ordinary errors.
        {"restart, klippy not ready", Effect::Restarts, klipper_rejection("Klippy is not ready"),
         Report::Error},
        {"restart, unknown command", Effect::Restarts,
         klipper_rejection("Unknown command:\"BED_LEVEL\""), Report::Error},
        {"restart, not homed", Effect::Restarts, klipper_rejection("Must home axis first"),
         Report::Error},
        {"halt, unknown command", Effect::Halts, klipper_rejection("Unknown command:\"PANIC\""),
         Report::Error},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(classify_macro_rpc_failure(row.effect, row.error) == row.report);
    }
}

// M112 and EMERGENCY_STOP are not gcode_macros, so a user reaches them only through a wrapper.
TEST_CASE("A macro wrapping M112 is a halt; one wrapping SAVE_CONFIG is a restart",
          "[macro][restart][halt]") {
    nlohmann::json settings = {
        {"gcode_macro PANIC", {{"gcode", "M112"}}},
        {"gcode_macro STOP_MIDDLE", {{"gcode", "PANIC"}}},
        {"gcode_macro STOP_OUTER", {{"gcode", "STOP_MIDDLE"}}},
        {"gcode_macro SAVE_IT", {{"gcode", "SAVE_CONFIG"}}},
        {"gcode_macro PLAIN", {{"gcode", "G28"}}},
    };

    const auto halting = analyze_host_halting_macros(settings);
    const auto restarting = analyze_host_restarting_macros(settings);

    REQUIRE(halting.count("PANIC") == 1);
    REQUIRE(halting.count("STOP_MIDDLE") == 1);
    REQUIRE(halting.count("STOP_OUTER") == 1);
    REQUIRE(halting.count("SAVE_IT") == 0);
    REQUIRE(halting.count("PLAIN") == 0);

    REQUIRE(restarting.count("SAVE_IT") == 1);
    REQUIRE(restarting.count("PANIC") == 0);
}

TEST_CASE("A macro reaching both a restart and a halt is reported as a halt",
          "[macro][restart][halt]") {
    // Ties go to the halt: the host is down either way, and promising a restart
    // is the failure this split exists to prevent.
    helix::PrinterDiscovery hw;
    nlohmann::json settings = {
        {"gcode_macro CLEANUP", {{"gcode", "SAVE_CONFIG\nM112"}}},
    };
    hw.set_host_restarting_macros(analyze_host_restarting_macros(settings));
    hw.set_host_halting_macros(analyze_host_halting_macros(settings));

    REQUIRE(hw.macro_restarts_host("CLEANUP"));
    REQUIRE(hw.macro_halts_host("CLEANUP"));
    REQUIRE(macro_host_effect("CLEANUP", hw) == MacroHostEffect::Halts);
}

TEST_CASE("An ordinary macro has no host effect", "[macro][restart][halt]") {
    helix::PrinterDiscovery hw;
    REQUIRE(macro_host_effect("LOAD_FILAMENT", hw) == MacroHostEffect::None);
    // And the name-only families still resolve without any discovery data.
    REQUIRE(macro_host_effect("M112", hw) == MacroHostEffect::Halts);
    REQUIRE(macro_host_effect("SAVE_CONFIG", hw) == MacroHostEffect::Restarts);
}

TEST_CASE("Print macros drive the LEDs when one reaches an LED command", "[macro][led]") {
    struct Row {
        const char* name;
        json settings;
        bool drives;
    };
    const Row rows[] = {
        {"start macro, through a wrapper",
         merge({macro_section("print_start", "    G28\n    _STATUS_HEATING\n    M190 S{bed}\n"),
                macro_section("_status_heating", "    SET_LED_EFFECT EFFECT=heating REPLACE=1\n")}),
         true},
        {"end macro, plain SET_LED",
         macro_section("end_print", "    TURN_OFF_HEATERS\n    SET_LED LED=chamber WHITE=0\n"),
         true},
        {"not a print macro, and a message only",
         merge({macro_section("lights_on", "    SET_LED LED=chamber WHITE=1\n"),
                macro_section("print_start",
                              "    G28\n    RESPOND MSG=\"SET_LED_EFFECT skipped\"\n")}),
         false},
    };
    PrinterDiscovery hw;
    for (const auto& row : rows) {
        INFO(row.name);
        hw.clear();
        CHECK_FALSE(hw.print_macros_drive_leds());
        hw.set_led_driving_macros(analyze_led_driving_macros(row.settings));
        CHECK(hw.print_macros_drive_leds() == row.drives);
    }
}
