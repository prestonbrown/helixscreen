// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_safety_limits_negative_min_temp.cpp
 * @brief #1353 - Klipper's negative min_temp / min_extrude_temp are clamped at 0.
 *
 * Klipper's `min_temp` is a sensor sanity floor. A printer with an unmounted or
 * open thermistor - the reported case was a six-tool toolchanger with no tools
 * fitted - is legitimately configured `min_temp: -100` so Klipper tolerates the open
 * reads. In SafetyLimits that number would let negative heater targets through
 * is_safe_temperature(), so both floors clamp at 0 where the value is adopted, on the
 * type itself (SafetyLimits::clamp_temperature_floors), and every reader inherits it.
 *
 * NOT in scope, deliberately: cold extrusion being permitted at all. A low
 * min_extrude_temp making is_extrusion_safe() permanently true is known and
 * accepted (see ui_panel_filament.cpp's StatusBranch comment, and the opt-in
 * bypass shipped by #978). These tests pin the clamp, nothing about the gate.
 */

#include "../../src/api/moonraker_api_internal.h"
#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_types.h"
#include "printer_state.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// The reporter's configuration: every extruder carries
/// min_temp: -100 so Klipper tolerates the open thermistor on an empty dock.
constexpr double kReportedMinTemp = -100.0;

/// Raised above the 400.0 SafetyLimits default so the parse produces an
/// observable change on the ceiling too - the signal that the temperature loop
/// ran at all, rather than the floors reading 0 because nothing was parsed.
constexpr double kProbeExtruderMaxTemp = 500.0;

/// Drives the real update_safety_limits_from_printer() against a mock whose
/// configfile.settings can carry a negative floor.
class NegativeMinTempFixture : public LVGLTestFixture {
  public:
    NegativeMinTempFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
        mock_client_.set_extruder_max_temp(kProbeExtruderMaxTemp);
    }

    ~NegativeMinTempFixture() override {
        // Ordered teardown, same rule as test_safety_limits_null_endstop.cpp:
        // drain before each owner dies so no queued callback outlives the state
        // it captured, or the SIGSEGV lands in whatever test constructs a
        // fixture next.
        helix::ui::UpdateQueue::instance().drain();
        api_.reset();
        helix::ui::UpdateQueue::instance().drain();
        state_.deinit_subjects();
    }

    /// Run the config parse to completion. Returns true if a callback fired.
    bool run_update() {
        std::atomic<bool> done{false};
        api_->update_safety_limits_from_printer([&]() { done.store(true); },
                                                [&](const MoonrakerError&) { done.store(true); });
        for (int i = 0; i < 200 && !done.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return done.load();
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
};

} // namespace

TEST_CASE("SafetyLimits: the clamp lifts negative floors to zero and leaves positive ones",
          "[1353][safety_limits]") {
    SafetyLimits limits;
    limits.min_temperature_celsius = kReportedMinTemp;
    limits.min_extrude_temp_celsius = 190.0;
    limits.max_temperature_celsius = kProbeExtruderMaxTemp;
    limits.set_min_extrude_temp_for("extruder1", kReportedMinTemp);
    limits.set_min_extrude_temp_for("extruder2", 190.0);

    limits.clamp_temperature_floors();

    CHECK(limits.min_temperature_celsius == Catch::Approx(0.0));
    CHECK(limits.min_extrude_temp_celsius == Catch::Approx(190.0));
    CHECK(limits.min_extrude_temp_for("extruder1") == Catch::Approx(0.0));
    CHECK(limits.min_extrude_temp_for("extruder2") == Catch::Approx(190.0));
    CHECK(limits.max_temperature_celsius == Catch::Approx(kProbeExtruderMaxTemp));
}

TEST_CASE_METHOD(NegativeMinTempFixture,
                 "Klipper's negative min_temp is not adopted, so no negative target is sent",
                 "[1353][safety_limits]") {
    mock_client_.set_extruder_min_temp(kReportedMinTemp);
    mock_client_.set_extruder_min_extrude_temp(kReportedMinTemp);
    REQUIRE(run_update());

    const SafetyLimits& limits = api_->get_safety_limits();
    // Without the ceiling the floors could read 0 because nothing was parsed.
    REQUIRE(limits.max_temperature_celsius == Catch::Approx(kProbeExtruderMaxTemp));
    CHECK(limits.min_temperature_celsius == Catch::Approx(0.0));
    CHECK(limits.min_extrude_temp_celsius == Catch::Approx(0.0));
    CHECK_FALSE(moonraker_internal::is_safe_temperature(-0.5, limits));

    // Validation is synchronous and runs ahead of any G-code generation.
    bool rejected = false;
    api_->set_temperature(
        "extruder", -50.0, []() {}, [&](const MoonrakerError&) { rejected = true; });
    CHECK(rejected);
    bool sane_rejected = false;
    api_->set_temperature(
        "extruder", 215.0, []() {}, [&](const MoonrakerError&) { sane_rejected = true; });
    CHECK_FALSE(sane_rejected);
    helix::ui::UpdateQueue::instance().drain();

    // Limits handed in directly are clamped the same way.
    SafetyLimits given;
    given.min_temperature_celsius = kReportedMinTemp;
    given.min_extrude_temp_celsius = kReportedMinTemp;
    api_->set_safety_limits(given);
    CHECK(api_->get_safety_limits().min_temperature_celsius == Catch::Approx(0.0));
    CHECK(api_->get_safety_limits().min_extrude_temp_celsius == Catch::Approx(0.0));
}

TEST_CASE_METHOD(NegativeMinTempFixture,
                 "Each extruder section's min_extrude_temp is adopted for that extruder",
                 "[safety_limits][multi_extruder]") {
    mock_client_.set_extruder_min_extrude_temp(170.0);
    mock_client_.set_config_settings_section(
        "extruder1", {{"min_temp", 0.0}, {"max_temp", 250.0}, {"min_extrude_temp", 200.0}});

    REQUIRE(run_update());

    const SafetyLimits& limits = api_->get_safety_limits();
    REQUIRE(limits.max_temp_for("extruder1") == Catch::Approx(250.0));
    CHECK(limits.min_extrude_temp_for("extruder1") == Catch::Approx(200.0));
    CHECK(limits.min_extrude_temp_for("extruder") == Catch::Approx(170.0));
    // The global stays the primary extruder's.
    CHECK(limits.min_extrude_temp_celsius == Catch::Approx(170.0));
}

// Call site 2: explicit limits - and what the user ends up reading
