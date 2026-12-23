// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The "Turn off when idle" picker for a firmware's idle light timer: which printers have
// one (the provider table), what a status reading selects, what a pick sends, and that the
// light hold's temporary suspend does not read as the user's choice.

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "led/idle_timer_picker.h"
#include "led/light_hold.h"
#include "moonraker_discovery_sequence.h"
#include "printer_discovery.h"
#include "printer_light_idle_state.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::light_hold;

using helix::PrinterDiscovery;
using nlohmann::json;

namespace {

PrinterDiscovery printer_with_objects(const json& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

IdleTimerReading reading(bool enabled, double timeout) {
    IdleTimerReading r;
    r.on_status(enabled, timeout);
    return r;
}

const IdleTimer kTimer{"led_idle_manager",
                       "SET_LED_IDLE_MANAGER TIMEOUT=", "SET_LED_IDLE_MANAGER ENABLE=1",
                       "SET_LED_IDLE_MANAGER ENABLE=0"};

} // namespace

TEST_CASE("idle timer: the provider table names the timer by firmware",
          "[light_hold][idle_timer]") {
    SECTION("led_idle_manager has one, with its commands") {
        const auto t = idle_timer(printer_with_objects({"extruder", "led_idle_manager"}));
        REQUIRE(t.has_value());
        CHECK(t->status_object == "led_idle_manager");
        CHECK(t->set_timeout_gcode_prefix == "SET_LED_IDLE_MANAGER TIMEOUT=");
        CHECK(t->enable_gcode == "SET_LED_IDLE_MANAGER ENABLE=1");
        CHECK(t->disable_gcode == "SET_LED_IDLE_MANAGER ENABLE=0");
    }
    SECTION("a printer without it has none") {
        CHECK_FALSE(idle_timer(printer_with_objects({"extruder", "heater_bed"})).has_value());
    }
    SECTION("QIDI SMART_STATUS matches a provider but has no timer") {
        const auto hw = printer_with_objects(
            {"extruder", "gcode_macro SMART_STATUS", "smart_output_pin caselight"});
        REQUIRE(provider_name(hw) == "QIDI SMART_STATUS");
        CHECK_FALSE(idle_timer(hw).has_value());
    }
}

TEST_CASE("idle timer: a pick sends the firmware's commands", "[light_hold][idle_timer]") {
    SECTION("Never disables") {
        CHECK(pick_gcodes(kTimer, 0, reading(true, 300.0)) ==
              std::vector<std::string>{"SET_LED_IDLE_MANAGER ENABLE=0"});
    }
    SECTION("a timeout on an enabled timer sets only the timeout") {
        CHECK(pick_gcodes(kTimer, 600, reading(true, 300.0)) ==
              std::vector<std::string>{"SET_LED_IDLE_MANAGER TIMEOUT=600"});
    }
    SECTION("a timeout on a disabled timer also enables it, after setting the timeout") {
        CHECK(pick_gcodes(kTimer, 60, reading(false, 300.0)) ==
              std::vector<std::string>{"SET_LED_IDLE_MANAGER TIMEOUT=60",
                                       "SET_LED_IDLE_MANAGER ENABLE=1"});
    }
}

TEST_CASE("idle timer: the light hold's suspend is not the user's setting",
          "[light_hold][idle_timer]") {
    IdleTimerReading r = reading(true, 300.0);

    r.set_suspended(true);
    r.on_status(false, std::nullopt); // the hold's LED_IDLE_MANAGER_OFF reaches the status

    SECTION("the row keeps showing the user's timeout") {
        CHECK(r.known());
        CHECK(r.shown_enabled());
        CHECK(build_picker(r).selected == 2);
        CHECK_FALSE(r.firmware_enabled());
    }
    SECTION("a timeout pick leaves the timer suspended: no enable command") {
        CHECK(pick_gcodes(kTimer, 600, r) ==
              std::vector<std::string>{"SET_LED_IDLE_MANAGER TIMEOUT=600"});
    }
    SECTION("a pick made meanwhile shows at once, since the firmware cannot confirm it") {
        r.note_pick_while_suspended(0);
        CHECK(build_picker(r).selected == 0);
        r.note_pick_while_suspended(1800);
        CHECK(build_picker(r).selected == 4);
    }
    SECTION("the timer coming back reports its real state again") {
        r.set_suspended(false);
        r.on_status(true, std::nullopt);
        CHECK(r.shown_enabled());
        r.on_status(false, std::nullopt);
        CHECK_FALSE(r.shown_enabled());
    }
}

TEST_CASE("idle timer: a pick is not assumed while the timer is live", "[light_hold][idle_timer]") {
    IdleTimerReading r = reading(true, 300.0);
    r.note_pick_while_suspended(0);
    CHECK(r.shown_enabled());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "idle timer: PrinterState reads the object its printer's firmware names",
                 "[light_hold][idle_timer]") {
    auto& state = get_printer_state();
    const json frame = {{"led_idle_manager", {{"enabled", true}, {"timeout", 600.0}}}};

    state.set_hardware(printer_with_objects({"extruder"}));
    state.update_from_status(frame);
    CHECK_FALSE(state.light_idle_state().reading().known());

    state.set_hardware(printer_with_objects({"extruder", "led_idle_manager"}));
    state.update_from_status(frame);
    CHECK(state.light_idle_state().reading().known());
    CHECK(build_picker(state.light_idle_state().reading()).selected == 3);

    state.set_hardware(printer_with_objects({"extruder"}));
    CHECK_FALSE(state.light_idle_state().reading().known());
}
