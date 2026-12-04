// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_safety_limits_null_endstop.cpp
 * @brief update_safety_limits_from_printer(): null handling, and the build volume it sets
 *
 * Klipper emits `position_endstop: null` in configfile.settings for any printer
 * configured with `endstop_pin: probe:z_virtual_endstop` — i.e. most
 * probe-equipped machines. A bare `.get<double>()` throws type_error.302 on
 * that null.
 *
 * The whole callback body is a single try block whose catch still calls
 * on_success(), so such a throw is invisible: every temperature limit parsed
 * AFTER the endstop line would silently keep its compiled default while the
 * connection reported success. These tests pin that the temperature-limit loop
 * still runs when the endstop is null.
 *
 * The endstop value itself is deliberately NOT asserted: 0.0mm is a legal
 * endstop, so the parse writes nothing at all rather than substituting a sentinel
 * a reader could not distinguish from a real value — and PrinterState exposes
 * it only through get_configured_z_offset_microns(), which prefers the probe
 * offset whenever a probe exists. The consequential behaviour (the temperature
 * limits survive a null endstop) is what these tests pin.
 */

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"

#include <atomic>
#include <chrono>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Extruder max_temp used by these tests. Must exceed
/// SafetyLimits::max_temperature_celsius (400.0) so that parsing it produces an
/// observable change — that is the signal for "the temperature loop ran".
constexpr double kProbeExtruderMaxTemp = 500.0;

class SafetyLimitsFixture : public LVGLTestFixture {
  public:
    SafetyLimitsFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
        mock_client_.set_extruder_max_temp(kProbeExtruderMaxTemp);
    }
    ~SafetyLimitsFixture() {
        // Ordered teardown: drain before each owner dies, so no queued callback
        // outlives the state it captured. Whatever is still queued when this
        // body returns gets executed by the NEXT test's HelixTestFixture ctor
        // drain, notifying freed subjects — a SIGSEGV in lv_subject_notify
        // blamed on whichever unrelated test constructs a fixture next. Same
        // rule ~XMLTestFixture follows for its own PrinterState.

        // notify_build_volume_changed() queues a lambda capturing `this` and
        // &build_volume_version_; run it while api_ is still alive.
        helix::ui::UpdateQueue::instance().drain();
        api_.reset();

        // update_safety_limits_from_printer() lands its results through
        // queue_update(); those callbacks capture state_'s subjects, which
        // die the moment this body returns.
        helix::ui::UpdateQueue::instance().drain();
        state_.deinit_subjects();
    }

    /// Drive update_safety_limits_from_printer to completion.
    /// Returns true if the success callback fired.
    bool run_update() {
        std::atomic<bool> done{false};
        api_->update_safety_limits_from_printer([&]() { done.store(true); },
                                                [&](const MoonrakerError&) { done.store(true); });
        for (int i = 0; i < 100 && !done.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return done.load();
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
};

} // namespace

TEST_CASE_METHOD(SafetyLimitsFixture, "numeric position_endstop parses the temperature limits",
                 "[safety_limits]") {
    // Baseline: with a numeric endstop the parse always reached the temperature
    // loop, so this passes even with a null-endstop bug. It exists to prove the assertion
    // below is measuring the null case specifically and not a broken harness.
    mock_client_.set_stepper_z_endstop_null(false);
    // A probe printer whose discovery saw no Z switch: the probe is the reference
    // until this read finds a numeric position_endstop.
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"gcode_move", "toolhead", "probe"}));
    hw.parse_config_keys(nlohmann::json{{"printer", {{"kinematics", "corexy"}}}});
    state_.set_hardware(hw);
    state_.set_printer_type_sync("Unknown Printer");
    REQUIRE(state_.profile_state().z_offset_calibration_strategy() ==
            ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
    REQUIRE(run_update());
    helix::ui::UpdateQueue::instance().drain();

    CHECK(api_->get_safety_limits().max_temperature_celsius ==
          Catch::Approx(kProbeExtruderMaxTemp));
    // The Z switch saves the offset, not the probe.
    CHECK(state_.profile_state().z_offset_calibration_strategy() ==
          ZOffsetCalibrationStrategy::ENDSTOP);
}

TEST_CASE_METHOD(SafetyLimitsFixture,
                 "null position_endstop does not abort the temperature-limit parse",
                 "[safety_limits]") {
    // A bare .get<double>() throws type_error.302 on the null endstop and
    // skips the temperature loop entirely, so max_temperature_celsius stays at
    // the compiled 400.0 default and this reads 400.0 instead of
    // kProbeExtruderMaxTemp.
    mock_client_.set_stepper_z_endstop_null(true);
    REQUIRE(run_update());

    CHECK(api_->get_safety_limits().max_temperature_celsius ==
          Catch::Approx(kProbeExtruderMaxTemp));
}

// The ESP32 firmware's discovery reads no configfile, so this read is where its build
// volume comes from. It lands in PrinterState's discovery, the one the API reads, and
// keeps what discovery derived beyond the travel.
TEST_CASE_METHOD(SafetyLimitsFixture,
                 "the configfile's stepper travel becomes the build volume every reader sees",
                 "[safety_limits][discovery_owner]") {
    BuildVolume declared{};
    declared.plate_x_max = 123.0f;
    helix::PrinterDiscovery hw;
    hw.set_build_volume(declared);
    state_.set_hardware(hw);

    REQUIRE(run_update());
    helix::ui::UpdateQueue::instance().drain();

    const BuildVolume& vol = state_.get_discovery().build_volume();
    CHECK(vol.x_max > 0.0f);
    CHECK(vol.y_max > 0.0f);
    CHECK(vol.z_max > 0.0f);
    CHECK(vol.plate_x_max == Catch::Approx(123.0f));
    CHECK(api_->hardware().build_volume().x_max == Catch::Approx(vol.x_max));
}
