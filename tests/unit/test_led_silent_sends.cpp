// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_led_silent_sends.cpp
 * @brief The LED sends that are NOT user commands must not claim the busy toast.
 *
 * The busy gate itself — a silent discretionary send queues fire-and-forget
 * without claiming the once-per-episode toast — is pinned in
 * test_moonraker_api_busy_guard.cpp against execute_gcode() directly. These
 * cases pin the CALLER chain above it: LedAutoState's theme apply on a
 * print-state transition, every branch of LedController::set_power() it
 * reaches (native turn-off, output-pin turn-off, LED-effect stop), and the
 * discovery-triggered startup-preference apply. All of them fire during print
 * start, inside the gate's window, so a dropped `silent` anywhere in the chain
 * claims the toast and the claim below fails.
 */

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_start_phase.h"
#include "printer_calibration_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <algorithm>
#include <memory>

#include "../catch_amalgamated.hpp"

namespace {

struct SilentSendFixture : public LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;

    SilentSendFixture() {
        // Detach any LedAutoState observers an earlier test left pointed at
        // another PrinterState.
        helix::led::LedAutoState::instance().deinit();

        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        lv_subject_set_int(state.temperature_state().get_active_extruder_target_subject(), 0);

        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, state);

        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit(); // fresh startup-preference latch for every case
        ctrl.init(api.get(), &client);

        helix::led::LedStripInfo chamber;
        chamber.id = "neopixel chamber_light";
        chamber.name = "neopixel chamber_light";
        chamber.backend = helix::led::LedBackendType::NATIVE;
        chamber.supports_color = true;
        chamber.supports_white = true;
        ctrl.native().add_strip(chamber);

        helix::led::LedStripInfo pin;
        pin.id = "output_pin cabinet";
        pin.name = "output_pin cabinet";
        pin.backend = helix::led::LedBackendType::OUTPUT_PIN;
        pin.is_pwm = true;
        ctrl.output_pin().add_pin(pin);

        // set_power(false) stops effects targeting the strips being turned
        // off, so one must exist for that branch to run.
        helix::led::LedEffectInfo breathing;
        breathing.name = "led_effect breathing";
        breathing.display_name = "Breathing";
        breathing.target_leds = {"neopixel chamber_light"};
        ctrl.effects().add_effect(breathing);
    }

    ~SilentSendFixture() override {
        drain();
        helix::led::LedAutoState::instance().deinit();
        helix::led::LedController::instance().deinit();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Arm the print-start window the busy gate reads. The phase subject is
    /// not one LedAutoState observes, so arming it triggers no LED send.
    void arm_print_start() {
        lv_subject_set_int(state.print_state().get_print_start_phase_subject(),
                           static_cast<int>(helix::PrintStartPhase::HOMING));
        REQUIRE(state.print_state().is_in_print_start());
    }

    bool sent_gcode_containing(const char* needle) const {
        const auto& history = client.gcode_script_history();
        return std::any_of(history.begin(), history.end(), [needle](const std::string& g) {
            return g.find(needle) != std::string::npos;
        });
    }
};

} // namespace

TEST_CASE_METHOD(SilentSendFixture,
                 "LedAutoState: a print-start action sends without claiming the busy toast",
                 "[led][silent_send]") {
    struct Case {
        helix::led::LedStateAction action;
        std::vector<std::string> strips;
        std::vector<const char*> sent;
    };
    // "off" takes every set_power(false) branch: effect stop, native and output-pin off.
    const Case c =
        GENERATE(Case{{"color", 0x00FF00, 100, "", 0, ""}, {"neopixel chamber_light"}, {"SET_LED"}},
                 Case{{"off", 0xFFFFFF, 100, "", 0, ""},
                      {"neopixel chamber_light", "output_pin cabinet"},
                      {"SET_LED_EFFECT", "SET_LED", "SET_PIN"}});
    CAPTURE(c.action.action_type);
    auto& as = helix::led::LedAutoState::instance();
    as.init(state);
    as.set_mapping("printing", c.action);
    as.set_strips(c.strips);
    as.set_enabled(true); // evaluate() applies the idle default outside the gate
    drain();
    client.clear_gcode_script_history();

    arm_print_start();
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    drain();

    for (const char* needle : c.sent) {
        INFO(needle);
        CHECK(sent_gcode_containing(needle)); // the send reached Klipper
    }
    CHECK(state.calibration_state().claim_busy_queue_toast()); // and claimed nothing
}

TEST_CASE_METHOD(SilentSendFixture,
                 "LedController: startup preference during print start claims no busy toast",
                 "[led][silent_send]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.set_led_on_at_start(true);
    ctrl.set_startup_brightness(80);

    arm_print_start();
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    ctrl.apply_startup_preference({"neopixel chamber_light"});
    drain();

    REQUIRE(sent_gcode_containing("SET_LED"));
    CHECK(state.calibration_state().claim_busy_queue_toast());
}

TEST_CASE_METHOD(
    SilentSendFixture,
    "LedController: a restored look sends the strip's own color and restarts its effect",
    "[led][chamber_light_sleep]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.update_from_status({{"neopixel chamber_light", {{"color_data", {{0.3, 0.2, 0.1, 0.4}}}}},
                             {"led_effect breathing", {{"enabled", true}}}});

    const auto look = ctrl.capture_look("neopixel chamber_light");
    REQUIRE(look.has_color);
    CHECK(look.w == Catch::Approx(0.4));
    REQUIRE(look.effects == std::vector<std::string>{"led_effect breathing"});

    client.clear_gcode_script_history();
    ctrl.restore_look("neopixel chamber_light", look, /*silent=*/true);
    drain();

    // The strip's own channels, not the controller's last look.
    CHECK(sent_gcode_containing("RED=0.3"));
    CHECK(sent_gcode_containing("WHITE=0.4"));
    CHECK(sent_gcode_containing("SET_LED_EFFECT EFFECT=breathing"));
    CHECK(state.calibration_state().claim_busy_queue_toast());
}
