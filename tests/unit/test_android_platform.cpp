// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "board_identity.h"
#include "platform_info.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::wizard::StepId;

static std::vector<StepSkip> all_steps() {
    std::vector<StepSkip> v;
    for (int i = 0; i < wizard::STEP_COUNT; ++i)
        v.push_back({static_cast<StepId>(i), false});
    return v;
}

static void skip(std::vector<StepSkip>& v, StepId s) {
    for (auto& e : v)
        if (e.id == s)
            e.skipped = true;
}

// Platform Detection Tests

// The app-store builds share every "no host of our own" rule, and only Android
// answers the Android-only questions (its nav bar, its keyboard, Play updates).
TEST_CASE("An iOS build is a sandboxed app like Android, and not Android", "[platform][ios]") {
    set_app_platform_override(AppPlatform::Ios);
    CHECK(is_sandboxed_app_platform());
    CHECK_FALSE(is_android_platform());
    CHECK_FALSE(platform_screen_power_supported());
    CHECK_FALSE(platform_host_terminal_supported());
    CHECK_FALSE(platform_update_channels_supported());

    set_app_platform_override(AppPlatform::Android);
    CHECK(is_sandboxed_app_platform());
    CHECK(is_android_platform());
    CHECK(platform_update_channels_supported());

    set_app_platform_override(std::nullopt);
    CHECK_FALSE(is_sandboxed_app_platform());
    CHECK(platform_screen_power_supported());

    set_platform_override(-1);
}

// Wizard step logic: id-based registry navigation

TEST_CASE("Wizard navigation and numbering pass over skipped steps", "[android][wizard]") {
    using S = StepId;
    // Empty is not pinned; `none` is "there is no such step".
    using Step = std::optional<std::optional<StepId>>;
    const std::optional<StepId> none;
    const std::vector<S> wifi{S::Wifi};
    const std::vector<S> middle{S::Wifi, S::AmsIdentify, S::LedSelect};
    const std::vector<S> early{S::Wifi, S::ScreenPower, S::RegionUnits, S::Appearance, S::Language};
    struct Row {
        std::vector<S> skipped;
        S from;
        Step next, prev;
        int number; // 1-based, counting visible steps before `from`; 0 is not pinned
    };
    const int last = wizard::STEP_COUNT;
    const Row rows[] = {
        {{}, S::TouchCalibration, S::Language, none, 1},
        {{}, S::Calibration, none, {}, last},
        {wifi, S::RegionUnits, S::ScreenPower, S::Appearance, 4},
        {wifi, S::ScreenPower, S::Connection, S::RegionUnits, 5},
        // Standing on a skipped step still finds the next visible one.
        {wifi, S::Wifi, S::Connection, S::ScreenPower, 6},
        {wifi, S::Connection, S::PrinterIdentify, S::ScreenPower, 6},
        {wifi, S::PrinterIdentify, {}, S::Connection, 7},
        {wifi, S::Calibration, none, {}, last - 1},
        {middle, S::FanSelect, S::FilamentSensor, {}, 0},
        {middle, S::FilamentSensor, {}, S::FanSelect, 10},
        {early, S::Connection, {}, S::TouchCalibration, 2},
        {{S::Wifi, S::ScreenPower, S::RegionUnits, S::Appearance, S::Language, S::TouchCalibration},
         S::Connection,
         {},
         none,
         1},
    };
    for (const Row& r : rows) {
        CAPTURE(static_cast<int>(r.from), r.skipped.size());
        auto v = all_steps();
        for (StepId s : r.skipped)
            skip(v, s);
        CHECK(wizard_visible_count(v) == wizard::STEP_COUNT - static_cast<int>(r.skipped.size()));
        CHECK(wizard_is_last(r.from, v) == (r.from == S::Calibration));
        if (r.number > 0)
            CHECK(wizard_display_number(r.from, v) == r.number);
        if (r.next)
            CHECK(wizard_next(r.from, v) == *r.next);
        if (r.prev)
            CHECK(wizard_prev(r.from, v) == *r.prev);
    }
}

// is_printer_embedded()
//
// The first-run wizard asks for a Moonraker address. On a package that runs ON
// the printer, Moonraker is on the same box and the question has exactly one
// answer, so the wizard's connected-fast-path treats it as nothing to ask.
// A desktop or Pi build has no such guarantee and must still ask.

TEST_CASE("is_printer_embedded follows the board", "[platform]") {
    set_printer_embedded_override(-1);

    board::set_current_override(board::Board::Generic);
    CHECK_FALSE(is_printer_embedded());

    for (board::Board b : {board::Board::Ad5m, board::Board::Ad5x, board::Board::Creator5,
                           board::Board::Creator5Pro, board::Board::K1, board::Board::K2,
                           board::Board::Cc1, board::Board::FlsunV400, board::Board::SnapmakerU1}) {
        board::set_current_override(b);
        INFO("board: " << board::info(b).key);
        CHECK(is_printer_embedded());
    }
    board::set_current_override(std::nullopt);
}
