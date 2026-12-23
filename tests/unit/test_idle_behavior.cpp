// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TEST_MIRROR_OK: drives the shipped PrinterCalibrationState::update_from_status and the
//                 real motion refusal path. ../busy_guard_fixture.h pulls in
//                 include/printer_state.h, include/moonraker_api.h and
//                 include/moonraker_client_mock.h.

#include "../busy_guard_fixture.h"
#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "led/idle_timer_picker.h"
#include "led/light_hold.h"
#include "moonraker_discovery_sequence.h"
#include "panel_factory.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_light_idle_state.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The "Turn off when idle" picker for a firmware's idle light timer: which printers have
// one (the provider table), what a status reading selects, what a pick sends, and that the
// light hold's temporary suspend does not read as the user's choice.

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

// IdlePrebuildGate decides when a deferred panel may be built ahead of its first
// visit: only after the printer has stayed connected for a few ticks, while
// nobody is touching the screen and nothing is open over the panels.
// IdlePrebuilder runs it from a timer, builds once and stops.

using helix::IdlePrebuilder;
using helix::IdlePrebuildGate;
using helix::IdlePrebuildInputs;

namespace {
constexpr uint32_t kQuiet = IdlePrebuildGate::kQuietMs;

IdlePrebuildInputs idle() {
    IdlePrebuildInputs in;
    in.connected = true;
    in.inactive_ms = kQuiet;
    return in;
}

IdlePrebuildInputs with_connected(bool c) {
    auto in = idle();
    in.connected = c;
    return in;
}

/// Ticks the gate through the settle ticks that cannot open it yet.
void settle(IdlePrebuildGate& gate) {
    for (int i = 1; i < IdlePrebuildGate::kSettleTicks; ++i) {
        CAPTURE(i);
        REQUIRE_FALSE(gate.tick(idle()));
    }
}
} // namespace

TEST_CASE("IdlePrebuildGate opens only once connected and settled, untouched, nothing open",
          "[panel_factory][idle_prebuild]") {
    IdlePrebuildGate gate;
    auto disconnected = with_connected(false);
    disconnected.inactive_ms = kQuiet * 10;
    for (int i = 0; i < 10; ++i) {
        REQUIRE_FALSE(gate.tick(disconnected));
    }

    // A disconnect restarts the settle count.
    settle(gate);
    REQUIRE_FALSE(gate.tick(disconnected));
    settle(gate);

    auto touched = idle();
    touched.inactive_ms = kQuiet - 1;
    auto busy = idle();
    busy.busy = true; // the wizard, a modal or an overlay
    for (int i = 0; i < IdlePrebuildGate::kSettleTicks; ++i) {
        REQUIRE_FALSE(gate.tick(touched));
        REQUIRE_FALSE(gate.tick(busy));
    }
    // Neither restarts the settle count.
    REQUIRE(gate.tick(idle()));
}

namespace {
class IdlePrebuilderFixture : public LVGLTestFixture {
  public:
    IdlePrebuilder::Hooks hooks() {
        return {[this] { return built; }, [this] { return inputs; },
                [this] {
                    ++builds;
                    built = true;
                }};
    }

    bool built = false;
    int builds = 0;
    IdlePrebuildInputs inputs = idle();
    IdlePrebuilder prebuilder;
};
} // namespace

TEST_CASE_METHOD(IdlePrebuilderFixture,
                 "IdlePrebuilder builds on a connected idle tick, then stops",
                 "[panel_factory][idle_prebuild]") {
    prebuilder.start(hooks());
    REQUIRE(prebuilder.running());

    for (int i = 0; i < IdlePrebuildGate::kSettleTicks; ++i) {
        prebuilder.tick();
    }
    REQUIRE(builds == 1);
    REQUIRE_FALSE(prebuilder.running());

    // A stopped prebuilder never builds again.
    prebuilder.tick();
    REQUIRE(builds == 1);
}

TEST_CASE_METHOD(IdlePrebuilderFixture,
                 "IdlePrebuilder stops without building once a visit built the panel",
                 "[panel_factory][idle_prebuild]") {
    prebuilder.start(hooks());
    built = true;

    prebuilder.tick();
    REQUIRE(builds == 0);
    REQUIRE_FALSE(prebuilder.running());
}

// The idle_timeout debounce, driven the way Moonraker drives it.
//
// The BusyGuardFixture cases cover the gate with the window already elapsed,
// which does not
// exercise the seam between them: that PrinterCalibrationState::update_from_status
// actually feeds IdleTimeoutBusy, and that the g-code guard reads the debounced
// view rather than the raw subject. Wiring either of those to the wrong place
// would leave both existing suites green.
//
// So this drives real status payloads and asserts on the real refusal path.
// The settle window is crossed with helix::BusyClock::advance_for_test(), which the tracker
// cannot tell apart from the time really passing.

namespace {

nlohmann::json idle_timeout(const char* state) {
    return nlohmann::json{{"idle_timeout", {{"state", state}}}};
}

} // namespace

TEST_CASE_METHOD(helix::BusyGuardFixture, "Clearing idle_timeout releases the guard immediately",
                 "[blocking_op][idle_timeout][e2e]") {
    // Asymmetric by design: no settle on the way down. Making the user wait an
    // extra second after a real homing finishes would be its own bug.
    state.update_from_status(idle_timeout("Printing"));
    helix::BusyClock::advance_for_test(helix::IdleTimeoutBusy::kSettle);
    REQUIRE(state.is_blocking_operation_active());

    state.update_from_status(idle_timeout("Ready"));
    CHECK_FALSE(state.is_blocking_operation_active());

    api->motion().move_axis('X', 10.0, 3000.0, nullptr,
                            [this](const MoonrakerError& err) { error_cb(err); });
    CHECK_FALSE(error_called);
    CHECK_FALSE(mock_client.gcode_script_history().empty());
}

TEST_CASE_METHOD(helix::BusyGuardFixture, "Repeated Printing reports do not re-arm the settle",
                 "[blocking_op][idle_timeout][e2e][regression]") {
    // Moonraker re-sends idle_timeout in status batches. If every repeat
    // restarted the window, a printer reporting faster than SETTLE would never
    // reach the blocking state at all — the debounce would be a hole in the
    // guard rather than a filter. Driven through the parse path because that is
    // where the repeats actually arrive.
    const auto reports = 3 * (helix::IdleTimeoutBusy::kSettle / std::chrono::milliseconds(20));
    bool blocked = false;
    for (long long report = 0; report < reports; ++report) {
        state.update_from_status(idle_timeout("Printing"));
        if (state.is_blocking_operation_active()) {
            blocked = true;
            break;
        }
        helix::BusyClock::advance_for_test(std::chrono::milliseconds(20));
    }
    CHECK(blocked);
}
