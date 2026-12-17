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
using helix::MoonrakerDiscoverySequence;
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

TEST_CASE("idle timer: the subscription asks for exactly its two fields",
          "[light_hold][idle_timer]") {
    const json with = MoonrakerDiscoverySequence::build_subscription_objects(
        printer_with_objects({"extruder", "led_idle_manager"}));
    REQUIRE(with.contains("led_idle_manager"));
    CHECK(with["led_idle_manager"] == json::array({"enabled", "timeout"}));

    const json without =
        MoonrakerDiscoverySequence::build_subscription_objects(printer_with_objects({"extruder"}));
    CHECK_FALSE(without.contains("led_idle_manager"));
}

TEST_CASE("idle timer: a status reading selects its row", "[light_hold][idle_timer]") {
    SECTION("disabled reads Never whatever the timeout") {
        const auto p = build_picker(reading(false, 300.0));
        CHECK(p.seconds == std::vector<int>{0, 60, 300, 600, 1800});
        CHECK(p.selected == 0);
    }
    SECTION("an offered timeout selects its own row") {
        CHECK(build_picker(reading(true, 60.0)).selected == 1);
        CHECK(build_picker(reading(true, 300.0)).selected == 2);
        CHECK(build_picker(reading(true, 1800.0)).selected == 4);
    }
    SECTION("a timeout off the list gets its own row in order, never a neighbor's") {
        const auto p = build_picker(reading(true, 900.0));
        CHECK(p.seconds == std::vector<int>{0, 60, 300, 600, 900, 1800});
        CHECK(p.seconds[static_cast<size_t>(p.selected)] == 900);
        const auto q = build_picker(reading(true, 7200.0));
        CHECK(q.seconds.back() == 7200);
        CHECK(q.selected == static_cast<int>(q.seconds.size()) - 1);
        const auto r = build_picker(reading(true, 30.0));
        CHECK(r.seconds == std::vector<int>{0, 30, 60, 300, 600, 1800});
        CHECK(r.selected == 1);
    }
    SECTION("a disabled timer with an off-list timeout adds no row") {
        CHECK(build_picker(reading(false, 900.0)).seconds.size() == 5);
    }
    SECTION("a fractional timeout selects the whole second it rounds to") {
        CHECK(build_picker(reading(true, 300.4)).selected == 2);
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

TEST_CASE("idle timer: unknown until both fields have been reported live",
          "[light_hold][idle_timer]") {
    IdleTimerReading r;
    CHECK_FALSE(r.known());
    r.on_status(true, std::nullopt);
    CHECK_FALSE(r.known());
    r.on_status(std::nullopt, 300.0);
    CHECK(r.known());

    IdleTimerReading held;
    held.set_suspended(true);
    held.on_status(false, 300.0);
    CHECK_FALSE(held.known());

    r.clear();
    CHECK_FALSE(r.known());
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

TEST_CASE("idle timer: Never is the user's only when known", "[light_hold][idle_timer]") {
    CHECK_FALSE(IdleTimerReading{}.user_disabled());
    CHECK(reading(false, 300.0).user_disabled());
    CHECK_FALSE(reading(true, 300.0).user_disabled());

    IdleTimerReading held;
    held.set_suspended(true);
    held.on_status(false, 300.0);
    CHECK_FALSE(held.user_disabled());
}
