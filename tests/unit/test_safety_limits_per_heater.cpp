// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_panel_filament.h"

#include "../../lvgl/lvgl.h"
#include "../../src/api/moonraker_api_internal.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/temperature_controller_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_types.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "temperature_controller.h"
#include "tool_state.h"

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using moonraker_internal::is_safe_temperature;
using namespace helix;

// #1355 - a heater's own max_temp bounds it, not one global 400C net.
//
// SafetyLimits::max_temperature_celsius defaults to 400 and the config parse
// only ever RAISED it:
//
//   if (max_temp > safety_limits_.max_temperature_celsius) { ... }
//
// A printer declaring `max_temp: 290` is strictly lower than the default, so it
// was discarded and 400 survived. The keypad offered 350C on a 290C machine and
// the user got a Klipper rejection instead of a bound.
//
// The obvious narrow fix - "adopt the highest observed max_temp unconditionally"
// - swaps one bug for a worse one. The bound is GLOBAL, shared by nozzle, bed
// and chamber, so a configfile.settings response exposing `heater_bed` but not
// `extruder` would seed a 120C ceiling and then reject every nozzle target.
// Today's widen-only code cannot do that, which is why it was written that way.
//
// So the ceilings go per-heater, keyed by Klipper object name, and the global
// stays a permissive sanity net that only widens. A heater the config never
// described falls back to that net rather than to another heater's number,
// which is the property the bed-only cases below pin.
//
// Sibling of the negative min_temp cases below (#1353): same parse, other
// end of the range. That one clamps a floor adopted verbatim; this one stops a
// compiled-in default outranking the config.

// The other half of #1355: the keypad's own ceiling.
//
// FilamentPanel handed its three keypads compiled-in members - nozzle 500
// (overwritten by the global 400 net), bed 150, chamber 150 - so every bed and
// chamber keypad in the app stopped at 150 regardless of what the printer said,
// and the nozzle offered 400 on a 290C machine. ControlsPanel had already been
// asking TemperatureController the same question for its three keypads, so this
// is the panel joining it rather than a second answer.

namespace {

/// A FilamentPanel with a real TemperatureController installed where
/// get_temperature_controller() looks for it.
struct KeypadCeilingFixture {
    MoonrakerClientMock client;
    helix::PrinterState state;
    MoonrakerAPI api;
    std::shared_ptr<helix::TemperatureController> controller;
    /// Built in the constructor BODY, after init_subjects(): the panel's constructor adds
    /// observers, and lv_subject_add_observer() on an uninitialized subject hands back a
    /// null one, leaking its context (#1279).
    std::unique_ptr<::FilamentPanel> panel;

    KeypadCeilingFixture()
        : client(MoonrakerClientMock::PrinterType::VORON_24), api(client, state),
          controller(std::make_shared<helix::TemperatureController>(state, &api)) {
        state.init_subjects(false);
        // Some observers watch the AmsState/ToolState singletons rather than `state`.
        helix::ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        helix::PanelWidgetManager::instance().register_shared_resource(controller);
        panel = std::make_unique<::FilamentPanel>(state, &api);
    }

    ~KeypadCeilingFixture() {
        // Ordered teardown, same rule as ParseFixture below. Constructing the
        // panel installs observe<int> guards, and each one queues its apply
        // on the UpdateQueue; a fixture that returns with them still queued
        // hands them to whichever test drains next, which then notifies the
        // subjects that died here (#1166, #1146). Drain before each owner dies.
        drain_update_queue();
        // The panel goes first, while the subjects it observes are still alive:
        // an ObserverGuard whose subject already died skips lv_observer_delete().
        panel.reset();
        helix::PanelWidgetManager::instance().clear_shared_resources();
        drain_update_queue();
        state.deinit_subjects();
    }

    /// Drain to empty, not one batch: a drained apply can enqueue follow-on
    /// work, and an apply still queued at test end gets discarded by the
    /// isolation listener — leaking the observer guard its closure captured
    /// (the FilamentPanel observe_int_* origins that red the 08-27 nightly's
    /// ASan leak gate as new).
    static void drain_update_queue() {
        auto& queue = helix::ui::UpdateQueue::instance();
        for (int pass = 0; pass < 4; ++pass) {
            if (helix::ui::UpdateQueueTestAccess::queue_empty(queue)) {
                break;
            }
            queue.drain_until_empty();
        }
    }

    /// The ceiling every heater keypad is handed (the temperature graph's,
    /// the thermistor tile's), asked of the printer's controller.
    float ceiling(helix::HeaterType type, int fallback) {
        return helix::keypad_ceiling(controller.get(), type, static_cast<float>(fallback));
    }
};

} // namespace

// The parse itself.
//
// Everything above pins the TYPE. None of it would notice
// update_safety_limits_from_printer() reverting to the widen-only form that
// caused #1355 - max_temp_for() would keep answering correctly about a map
// nothing had filled in. These drive the real parse against the mock's real
// configfile.settings, so a revert of the adoption half goes red on its own.
//
// Both sections the mock reports sit BELOW the 400C default (heater_bed is a
// hardcoded 120), which is the property that makes them a pin: widen-only
// discards a number lower than what it already holds.

namespace {

constexpr double HOTEND_MAX_TEMP = 290.0; ///< The reported machine: below the 400 default.
constexpr double kMockBedMaxTemp = 120.0; ///< What the mock hardcodes for heater_bed.

class ParseFixture : public LVGLTestFixture {
  public:
    ParseFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
        mock_client_.set_extruder_max_temp(HOTEND_MAX_TEMP);
    }

    ~ParseFixture() override {
        // Ordered teardown, same rule as above:
        // drain before each owner dies so no queued callback outlives the state it
        // captured.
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
    helix::PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
};

} // namespace

TEST_CASE("The config parse adopts each heater's ceiling and keeps the global one permissive",
          "[safety_limits][1355]") {
    ParseFixture f;
    REQUIRE(f.run_update());

    const SafetyLimits& limits = f.api_->get_safety_limits();
    REQUIRE(limits.max_temp_for("extruder") == HOTEND_MAX_TEMP);
    REQUIRE(limits.max_temp_for("heater_bed") == kMockBedMaxTemp);
    // A 120C bed must never bound callers with no heater name to hand.
    CHECK(limits.max_temperature_celsius >= 400.0);
    CHECK(limits.max_temp_for("chamber") >= 400.0);
    CHECK_FALSE(is_safe_temperature(350.0, limits, "extruder"));
    CHECK(is_safe_temperature(280.0, limits, "extruder"));
}

// Queued op-button updates before init_subjects (prestonbrown/helixscreen#1393)

TEST_CASE_METHOD(KeypadCeilingFixture,
                 "A queued op-button update before init_subjects touches nothing",
                 "[safety_limits][1393]") {
    // The shard-crash shape: the panel is constructed (observers installed,
    // updates queueable) but its subjects were never initialized, and a
    // subject change queues update_filament_op_buttons() onto the UpdateQueue.
    // The guard makes that a no-op instead of a walk over indeterminate
    // lv_subject_t memory (0xbe-filled load_disabled_subject_ in the crash
    // dumps). Driving it through the queue is the point - the direct call is
    // synchronous and cannot express the race.
    REQUIRE(panel != nullptr);
    REQUIRE_FALSE(panel->are_subjects_initialized());

    lv_subject_set_int(helix::ToolState::instance().get_active_tool_subject(), 1);
    helix::ui::UpdateQueue::instance().drain();

    // Still un-initialized, still intact: the update never ran.
    REQUIRE_FALSE(panel->are_subjects_initialized());
}

// #1353 - Klipper's negative min_temp / min_extrude_temp are clamped at 0.
//
// Klipper's `min_temp` is a sensor sanity floor. A printer with an unmounted or
// open thermistor - the reported case was a six-tool toolchanger with no tools
// fitted - is legitimately configured `min_temp: -100` so Klipper tolerates the open
// reads. In SafetyLimits that number would let negative heater targets through
// is_safe_temperature(), so both floors clamp at 0 where the value is adopted, on the
// type itself (SafetyLimits::clamp_temperature_floors), and every reader inherits it.
//
// NOT in scope, deliberately: cold extrusion being permitted at all. A low
// min_extrude_temp making is_extrusion_safe() permanently true is known and
// accepted (see ui_panel_filament.cpp's StatusBranch comment, and the opt-in
// bypass shipped by #978). These tests pin the clamp, nothing about the gate.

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
        // Ordered teardown, same rule as above:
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

// update_safety_limits_from_printer(): null handling, and the build volume it sets
//
// Klipper emits `position_endstop: null` in configfile.settings for any printer
// configured with `endstop_pin: probe:z_virtual_endstop` — i.e. most
// probe-equipped machines. A bare `.get<double>()` throws type_error.302 on
// that null.
//
// The whole callback body is a single try block whose catch still calls
// on_success(), so such a throw is invisible: every temperature limit parsed
// AFTER the endstop line would silently keep its compiled default while the
// connection reported success. These tests pin that the temperature-limit loop
// still runs when the endstop is null.
//
// The endstop value itself is deliberately NOT asserted: 0.0mm is a legal
// endstop, so the parse writes nothing at all rather than substituting a sentinel
// a reader could not distinguish from a real value — and PrinterState exposes
// it only through get_configured_z_offset_microns(), which prefers the probe
// offset whenever a probe exists. The consequential behaviour (the temperature
// limits survive a null endstop) is what these tests pin.

namespace {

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

TEST_CASE_METHOD(SafetyLimitsFixture, "a numeric position_endstop selects the Z switch strategy",
                 "[safety_limits]") {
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
// volume comes from. It lands in PrinterState's discovery and keeps what discovery
// derived beyond the travel.
TEST_CASE_METHOD(SafetyLimitsFixture,
                 "the configfile's stepper travel becomes the discovery's build volume",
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
}

TEST_CASE("a target is bounded by the ceiling of the heater it names", "[safety_limits][1355]") {
    using Ceilings = std::map<std::string, double>;
    const Ceilings typical{{"extruder", 290.0}, {"heater_bed", 120.0}};
    const Ceilings two_tools{{"extruder", 300.0}, {"extruder1", 500.0}, {"heater_bed", 120.0}};
    // TemperatureController sends the whole section header, so that is the key.
    const Ceilings chamber{{"heater_generic chamber_heater", 60.0}};

    struct Row {
        const char* name;
        Ceilings given;
        const char* heater;
        double ceiling;
        double target;
        bool allowed;
    };
    const Row rows[] = {
        {"at the hotend's own max", typical, "extruder", 290.0, 290.0, true},
        {"above the hotend's max", typical, "extruder", 290.0, 350.0, false},
        {"below zero", typical, "extruder", 290.0, -1.0, false},
        {"above the bed's max", typical, "heater_bed", 120.0, 250.0, false},
        {"never described: the global net", typical, "chamber", 400.0, 399.0, true},
        // "Highest observed wins" would make 120C the ceiling for every heater.
        {"a bed-only config leaves the nozzle",
         {{"heater_bed", 120.0}},
         "extruder",
         400.0,
         250.0,
         true},
        {"no config at all", {}, "heater_bed", 400.0, 399.0, true},
        {"a high-temp tool", two_tools, "extruder1", 500.0, 450.0, true},
        {"the other tool", two_tools, "extruder", 300.0, 450.0, false},
        {"a generic chamber heater", chamber, "heater_generic chamber_heater", 60.0, 80.0, false},
        {"another case", chamber, "Heater_Generic Chamber_Heater", 60.0, 55.0, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        SafetyLimits limits;
        limits.heater_max_temp_celsius = row.given;
        CHECK(limits.max_temperature_celsius == 400.0);
        CHECK(limits.max_temp_for(row.heater) == row.ceiling);
        CHECK(is_safe_temperature(row.target, limits, row.heater) == row.allowed);
    }
    // With no heater named, only the global net applies.
    SafetyLimits limits;
    limits.heater_max_temp_celsius = typical;
    CHECK(is_safe_temperature(350.0, limits));
}

TEST_CASE("An upper-cased section header is stored where the lookup will find it",
          "[safety_limits][1355]") {
    // Klipper keeps whatever case the user wrote a section header in, and the discovery
    // name carries it through: `heater_generic CHAMBER` is a real shape. A ceiling stored
    // under a key the lookup cannot reach falls back to the permissive global.
    SafetyLimits limits;
    limits.set_max_temp_for("heater_generic CHAMBER", 70.0);

    // The key itself is folded, not just the lookup.
    REQUIRE(limits.heater_max_temp_celsius.count("heater_generic chamber") == 1);

    REQUIRE(limits.max_temp_for("heater_generic CHAMBER") == 70.0);
    REQUIRE(limits.max_temp_for("heater_generic chamber") == 70.0);
    REQUIRE_FALSE(is_safe_temperature(200.0, limits, "heater_generic CHAMBER"));
    REQUIRE(is_safe_temperature(65.0, limits, "heater_generic CHAMBER"));
}

TEST_CASE("The parse records a temperature_fan's own max_temp", "[safety_limits][heater_generic]") {
    // A temperature_fan target is settable from the thermistor tile, whose keypad
    // ceiling is this per-object max_temp.
    ParseFixture f;
    f.mock_client_.set_config_settings_section("temperature_fan exhaust", {{"max_temp", 70.0}});
    f.mock_client_.set_config_settings_section("heater_generic filament_dryer",
                                               {{"max_temp", 90.0}});
    REQUIRE(f.run_update());

    const SafetyLimits& limits = f.api_->get_safety_limits();
    REQUIRE(limits.has_max_temp_for("temperature_fan exhaust"));
    REQUIRE(limits.max_temp_for("temperature_fan exhaust") == 70.0);
    REQUIRE(limits.max_temp_for("heater_generic filament_dryer") == 90.0);
}
