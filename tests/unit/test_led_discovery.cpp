// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "config.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

/// Same fixture-less leak as the rest of the LED files: the discovery tests that
/// drive LedController::init() leave its deferred connection-state notification
/// queued for whichever test drains next (prestonbrown/helixscreen#1167). The
/// drain runs while the controller and its subjects are still alive, before
/// HelixTestFixture's own teardown.
struct LedDiscoveryFixture : public HelixTestFixture {
    ~LedDiscoveryFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

// The LED keyword match is a substring match, so LIGHTS and LIGHTING count. The
// exclusions match whole words, or they eat LED macros that contain one.
TEST_CASE_METHOD(LedDiscoveryFixture,
                 "PrinterDiscovery sorts an object into effect, LED macro, strip or none",
                 "[led][discovery]") {
    enum class Kind { Effect, Macro, Strip, Neither };
    struct Row {
        const char* object;
        Kind kind;
        const char* name; // as listed
    };
    const Row rows[] = {
        {"led_effect breathing", Kind::Effect, "led_effect breathing"},
        {"led_effect status_effect", Kind::Effect, "led_effect status_effect"}, // not an [led]
        {"neopixel chamber_light", Kind::Strip, "neopixel chamber_light"},
        {"led case_light", Kind::Strip, "led case_light"},
        {"gcode_macro LIGHTS_ON", Kind::Macro, "LIGHTS_ON"},
        {"gcode_macro LIGHTS_OFF", Kind::Macro, "LIGHTS_OFF"},
        {"gcode_macro LED_PARTY", Kind::Macro, "LED_PARTY"},
        {"gcode_macro LAMP_TOGGLE", Kind::Macro, "LAMP_TOGGLE"},
        {"gcode_macro BACKLIGHT_SET", Kind::Macro, "BACKLIGHT_SET"},
        {"gcode_macro LED_RAPID_FLASH", Kind::Macro, "LED_RAPID_FLASH"}, // "PID" inside
        {"gcode_macro LED_HOMED", Kind::Macro, "LED_HOMED"},             // "HOME" inside
        {"gcode_macro BACKLIGHT_CANCELLED", Kind::Macro, "BACKLIGHT_CANCELLED"},
        {"gcode_macro LED_PROBED", Kind::Macro, "LED_PROBED"},
        {"gcode_macro PRINT_START", Kind::Neither, ""},
        {"gcode_macro PRINT_END", Kind::Neither, ""},
        {"gcode_macro M600", Kind::Neither, ""},
        {"gcode_macro BED_MESH_CALIBRATE", Kind::Neither, ""},
        {"gcode_macro HOME_ALL", Kind::Neither, ""},
        {"gcode_macro PARK_TOOLHEAD", Kind::Neither, ""},
        {"gcode_macro SET_VELOCITY", Kind::Neither, ""},
        {"gcode_macro START_PRINT", Kind::Neither, ""},
        {"gcode_macro LED_PAUSE", Kind::Neither, ""},
        {"gcode_macro LIGHT_Z_TILT", Kind::Neither, ""},
        {"gcode_macro PROBE_LED_DIM", Kind::Neither, ""},
        {"gcode_macro LED_CALIBRATE", Kind::Neither, ""},
    };
    for (const Row& row : rows) {
        INFO(row.object);
        helix::PrinterDiscovery discovery;
        discovery.parse_objects(nlohmann::json::array({row.object}));
        const auto listed = [&](Kind kind) {
            return row.kind == kind ? std::vector<std::string>{row.name}
                                    : std::vector<std::string>{};
        };
        CHECK(discovery.led_effects() == listed(Kind::Effect));
        CHECK(discovery.led_macros() == listed(Kind::Macro));
        CHECK(discovery.leds() == listed(Kind::Strip));
        CHECK(discovery.has_led_effects() == (row.kind == Kind::Effect));
        CHECK(discovery.has_led_macros() == (row.kind == Kind::Macro));
        CHECK(discovery.has_led() == (row.kind == Kind::Strip));
    }
}

TEST_CASE_METHOD(LedDiscoveryFixture,
                 "LedController discover_from_hardware with effects and macros",
                 "[led][discovery]") {
    helix::PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array(
        {"neopixel chamber_light", "led_effect breathing", "led_effect fire_comet",
         "gcode_macro LIGHTS_ON", "gcode_macro LIGHTS_OFF", "gcode_macro LED_PARTY"});
    discovery.parse_objects(objects);

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();

    ctrl.init(nullptr, nullptr);
    ctrl.discover_from_hardware(discovery);

    // Native backend
    REQUIRE(ctrl.native().is_available());
    REQUIRE(ctrl.native().strips().size() == 1);

    // Effects backend
    REQUIRE(ctrl.effects().is_available());
    REQUIRE(ctrl.effects().effects().size() == 2);
    REQUIRE(ctrl.effects().effects()[0].display_name == "Breathing");
    REQUIRE(ctrl.effects().effects()[0].icon_hint == "air");
    REQUIRE(ctrl.effects().effects()[1].display_name == "Fire Comet");

    // Discovered macros stored as candidates (for UI dropdown)
    REQUIRE(ctrl.discovered_macros().size() == 3);
    REQUIRE(std::find(ctrl.discovered_macros().begin(), ctrl.discovered_macros().end(),
                      "LIGHTS_ON") != ctrl.discovered_macros().end());

    // LIGHTS_ON/LIGHTS_OFF is an unambiguous pair, so it is seeded as a ready-to-use
    // ON_OFF device. LED_PARTY has no partner and stays a candidate for the dropdown.
    REQUIRE(ctrl.macro().macros().size() == 1);
    REQUIRE(ctrl.macro().is_available() == true);
    REQUIRE(ctrl.macro().macros()[0].on_macro == "LIGHTS_ON");
    REQUIRE(ctrl.macro().macros()[0].off_macro == "LIGHTS_OFF");
    REQUIRE(ctrl.macro().macros()[0].type == helix::led::MacroLedType::ON_OFF);

    // native + effects + the seeded macro device
    auto backends = ctrl.available_backends();
    REQUIRE(backends.size() == 3);

    ctrl.deinit();
}
