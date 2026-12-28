// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/ui/wizard/wizard_step_registry.h"
#include "../helix_test_fixture.h"
#include "core/static_panel_registry.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::wizard::StepId;

static std::vector<helix::StepSkip> full_vec() {
    std::vector<helix::StepSkip> v;
    for (int i = 0; i < helix::wizard::STEP_COUNT; ++i)
        v.push_back({static_cast<StepId>(i), false});
    return v;
}

TEST_CASE("Navigation visits the pages that are not skipped, both ways",
          "[wizard][step_logic][preset][idnav]") {
    using S = StepId;
    struct Row {
        const char* name;
        std::vector<S> visited;
    };
    const Row rows[] = {
        {"nothing skipped",
         {S::TouchCalibration, S::Language, S::Appearance, S::RegionUnits, S::ScreenPower, S::Wifi,
          S::Connection, S::PrinterIdentify, S::HeaterSelect, S::FanSelect, S::AmsIdentify,
          S::LedSelect, S::FilamentSensor, S::Preferences, S::Summary, S::Telemetry,
          S::Calibration}},
        {"first-run preset",
         {S::TouchCalibration, S::Language, S::Appearance, S::RegionUnits, S::ScreenPower,
          S::Connection, S::Preferences, S::Telemetry}},
        {"first-run preset, connection auto-validated",
         {S::TouchCalibration, S::Language, S::Appearance, S::RegionUnits, S::ScreenPower,
          S::Preferences, S::Telemetry}},
        {"added preset printer", {S::Connection, S::Preferences, S::Summary, S::Calibration}},
        {"gaps among the hardware pages",
         {S::TouchCalibration, S::Language, S::Appearance, S::RegionUnits, S::ScreenPower, S::Wifi,
          S::Connection, S::PrinterIdentify, S::FanSelect, S::FilamentSensor, S::Preferences,
          S::Summary, S::Telemetry, S::Calibration}},
        {"last two skipped",
         {S::TouchCalibration, S::Language, S::Appearance, S::RegionUnits, S::ScreenPower, S::Wifi,
          S::Connection, S::PrinterIdentify, S::HeaterSelect, S::FanSelect, S::AmsIdentify,
          S::LedSelect, S::FilamentSensor, S::Preferences, S::Summary}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto v = full_vec();
        for (auto& e : v) {
            e.skipped =
                std::find(row.visited.begin(), row.visited.end(), e.id) == row.visited.end();
        }
        const int count = static_cast<int>(row.visited.size());
        CHECK(helix::wizard_visible_count(v) == count);
        for (int i = 0; i < count; ++i) {
            const S step = row.visited[i];
            CAPTURE(i);
            CHECK(helix::wizard_display_number(step, v) == i + 1);
            CHECK(helix::wizard_is_last(step, v) == (i == count - 1));
            if (i + 1 < count) {
                CHECK(helix::wizard_next(step, v) == row.visited[i + 1]);
            } else {
                CHECK_FALSE(helix::wizard_next(step, v).has_value());
            }
            if (i > 0) {
                CHECK(helix::wizard_prev(step, v) == row.visited[i - 1]);
            } else {
                CHECK_FALSE(helix::wizard_prev(step, v).has_value());
            }
        }
    }
}

// The registry cases drive the live step singletons. The context is built directly, not by
// build_context(), which needs a live app.
static helix::wizard::StepContext preset_ctx(bool has_preset, int printers) {
    helix::wizard::StepContext c;
    c.preset = helix::wizard_preset_plan(has_preset, printers);
    c.is_subsequent_printer = printers > 1;
    return c;
}

TEST_CASE("registry: preset printers skip hardware; summary and telemetry follow first-run",
          "[wizard][step_logic][regression]") {
    auto skips = [](int printers, StepId id) {
        const auto ctx = preset_ctx(/*has_preset=*/true, printers);
        return helix::wizard::step_by_id(id)->should_skip(ctx);
    };
    for (const int printers : {1, 2}) {
        for (const StepId id : {StepId::PrinterIdentify, StepId::HeaterSelect, StepId::FanSelect,
                                StepId::AmsIdentify, StepId::LedSelect, StepId::FilamentSensor}) {
            CAPTURE(printers, static_cast<int>(id));
            CHECK(skips(printers, id));
        }
    }
    CHECK(skips(1, StepId::Summary));
    CHECK_FALSE(skips(1, StepId::Telemetry));
    CHECK_FALSE(skips(2, StepId::Summary));
    CHECK(skips(2, StepId::Telemetry));
}

TEST_CASE("registry: Calibration is the last setup page, after Telemetry",
          "[wizard][step_logic][calibration_run]") {
    const auto v = helix::wizard::steps();
    REQUIRE(v.size() == static_cast<size_t>(helix::wizard::STEP_COUNT));
    CHECK(v.back()->id() == StepId::Calibration);
    CHECK(std::string(v.back()->component_name()) == "wizard_calibration");
    CHECK(static_cast<int>(StepId::Calibration) == static_cast<int>(StepId::Telemetry) + 1);
    CHECK(helix::wizard_is_last(StepId::Calibration, full_vec()));

    // With no printer to calibrate it is skipped, and the page before it
    // finishes setup.
    helix::wizard::StepContext no_printer;
    CHECK(v.back()->should_skip(no_printer));
    auto skipped = full_vec();
    skipped.back().skipped = true;
    CHECK(helix::wizard_is_last(StepId::Telemetry, skipped));
}

TEST_CASE_METHOD(HelixTestFixture,
                 "registry: step_by_id stays valid after panel teardown (3rd-printer UAF)",
                 "[wizard][step_logic][regression]") {
    // First wizard session: fetch a step and exercise its vtable.
    helix::wizard::Step* before = helix::wizard::step_by_id(StepId::HeaterSelect);
    REQUIRE(before != nullptr);
    REQUIRE(before->id() == StepId::HeaterSelect);

    // Simulate the wizard tearing down between printer adds: StaticPanelRegistry
    // frees the lazily-created step singletons. The old registry cached raw Step*
    // in a static vector, so the NEXT fetch returned dangling pointers and a
    // virtual call crashed (SIGSEGV adding a 3rd printer). The registry must now
    // hand back a freshly recreated, live step.
    StaticPanelRegistry::instance().destroy_all();

    helix::wizard::Step* after = helix::wizard::step_by_id(StepId::HeaterSelect);
    REQUIRE(after != nullptr);
    REQUIRE(after->id() == StepId::HeaterSelect); // virtual call on a live object
    REQUIRE(std::string(after->component_name()) == "wizard_heater_select");
}

// The "preset" marker is written by printer-identify's cleanup(), which runs on Back as well
// as Next, and a preset collapses the hardware pages and the summary. So an interrupted
// wizard's marker must not be authoritative in the next process.
TEST_CASE("Preset authority: a provisional marker counts only when completed or set this run",
          "[wizard][step_logic][preset][regression]") {
    struct Row {
        const char* name;
        bool marker, provisional, completed, this_session, authoritative;
    };
    const Row rows[] = {
        {"no marker", false, false, false, false, false},
        {"no marker, all else set", false, true, true, true, false},
        {"seeded by the installer", true, false, false, false, true},
        {"provisional, wizard completed", true, true, true, false, true},
        {"provisional, wizard interrupted", true, true, false, false, false},
        {"provisional, applied by this run", true, true, false, true, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::wizard_preset_is_authoritative(row.marker, row.provisional, row.completed,
                                                    row.this_session) == row.authoritative);
    }

    // With no authoritative preset the hardware pages come back.
    const auto ctx = preset_ctx(/*has_preset=*/false, /*printers=*/1);
    for (const StepId id : {StepId::PrinterIdentify, StepId::HeaterSelect, StepId::FanSelect}) {
        CHECK_FALSE(helix::wizard::step_by_id(id)->should_skip(ctx));
    }

    helix::wizard_reset_preset_session_state();
    CHECK_FALSE(helix::wizard_preset_applied_this_session());
    helix::wizard_mark_preset_applied_this_session();
    CHECK(helix::wizard_preset_applied_this_session());
    helix::wizard_reset_preset_session_state();
    CHECK_FALSE(helix::wizard_preset_applied_this_session());
}

// Without an authoritative preset the page total is an estimate until the connection has
// discovered the printer: Next can pass Connection without discovery (the Klipper escape
// hatch and the #1161 watchdog).
TEST_CASE("Total settles after a discovered connection, or at once with a preset",
          "[1550][wizard][step_logic]") {
    struct Row {
        StepId step;
        bool preset, discovered, settled;
    };
    const Row rows[] = {
        {StepId::TouchCalibration, false, true, false}, {StepId::Connection, false, true, false},
        {StepId::PrinterIdentify, false, true, true},   {StepId::Telemetry, false, true, true},
        {StepId::PrinterIdentify, false, false, false}, {StepId::Telemetry, false, false, false},
        {StepId::TouchCalibration, true, false, true},  {StepId::Connection, true, false, true},
    };
    auto v = full_vec();
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.step), row.preset, row.discovered);
        CHECK(helix::wizard_total_is_settled(row.step, v, row.preset, row.discovered) ==
              row.settled);
    }

    // A step missing from the vector settles only through the preset.
    v.pop_back();
    CHECK_FALSE(helix::wizard_total_is_settled(StepId::Calibration, v, false, true));
    CHECK(helix::wizard_total_is_settled(StepId::Calibration, v, true, false));
}

TEST_CASE("A Next onto Connection waits only for a local Moonraker that may still come up",
          "[wizard][step_logic][connection_wait]") {
    using M = helix::ConnectionMove;
    using C = helix::ConnectionState;
    const uint32_t limit = helix::kWizardConnectionWaitMs;
    struct Row {
        bool nothing_to_ask;
        bool known;
        bool local;
        C state;
        uint32_t waited;
        M move;
    };
    for (const Row& r : {Row{true, true, true, C::DISCONNECTED, 0, M::Wait},
                         Row{true, false, true, C::CONNECTING, limit - 1, M::Wait},
                         Row{true, false, false, C::CONNECTED, 0, M::Wait},
                         Row{true, false, true, C::CONNECTED, limit, M::Show},
                         Row{true, true, false, C::CONNECTED, limit, M::Skip},
                         Row{true, true, true, C::DISCONNECTED, limit, M::Show},
                         Row{true, true, true, C::FAILED, 0, M::Show},
                         Row{true, true, false, C::DISCONNECTED, 0, M::Show},
                         Row{false, true, true, C::CONNECTED, 0, M::Show}}) {
        CAPTURE(r.nothing_to_ask, r.known, r.local, static_cast<int>(r.state), r.waited);
        CHECK(helix::wizard_connection_move(r.nothing_to_ask, r.known, r.local, r.state,
                                            r.waited) == r.move);
    }
}
