// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_error_helper.cpp
 * @brief AmsErrorHelper is the one place every AMS backend spells a gcode tool
 * number and a physical position for the user.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_backend_mock_timing_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/scoped_language.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_error.h"
#include "ams_types.h"
#include "display_numbering.h"
#include "lvgl.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

// A toast names the backend's own word and the number printed on the machine; the
// technical detail keeps the storage index a log reader wants.

TEST_CASE("a position error names the backend's noun, 1-based", "[ams][numbering]") {
    const auto empty = AmsErrorHelper::slot_not_available(ui::LaneNoun::Gate, 2);
    CHECK(empty.user_msg == "Gate 3: No filament");
    CHECK(empty.technical_msg == "Slot 2 has no filament loaded");
    // invalid_slot names the kind: no position exists to compose a label from.
    const auto invalid = AmsErrorHelper::invalid_slot(ui::LaneNoun::Feeder, 7, 3);
    CHECK(invalid.user_msg == "Feeder: Invalid number");
    CHECK(invalid.technical_msg == "Slot 7 out of range (0-3)");
    // Backends pass a negative index through; the message still says which.
    CHECK(AmsErrorHelper::slot_not_available(ui::LaneNoun::Gate, -1).user_msg ==
          "Gate -1: No filament");
}

TEST_CASE("the suggested span is written the way the labels are", "[ams][numbering]") {
    // max_slot arrives 0-based; -1 is "nothing reported yet". The noun is not in the
    // suggestion: the user_msg prefix already names it.
    struct Row {
        const char* name;
        bool zero_based;
        ui::LaneNoun noun;
        int index;
        int max_slot;
        const char* suggestion;
    };
    const Row rows[] = {
        {"four lanes", false, ui::LaneNoun::Lane, 9, 3, "Select a valid number (1-4)"},
        {"sixteen slots", false, ui::LaneNoun::Slot, 99, 15, "Select a valid number (1-16)"},
        {"zero-based", true, ui::LaneNoun::Gate, 9, 3, "Select a valid number (0-3)"},
        {"zero-based, one position", true, ui::LaneNoun::Gate, 4, 0, "Select a valid number (0-0)"},
        // A guard testing the raw max_slot 0 would drop the span.
        {"one position", false, ui::LaneNoun::Slot, 4, 0, "Select a valid number (1-1)"},
        {"no positions", false, ui::LaneNoun::Lane, 0, -1, "Select a valid number"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::optional<ScopedZeroLaneNumbering> zero;
        if (row.zero_based) {
            zero.emplace();
        }
        CHECK(AmsErrorHelper::invalid_slot(row.noun, row.index, row.max_slot).suggestion ==
              row.suggestion);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a position error translates frame and prefix as one locale",
                 "[ams][numbering][i18n]") {
    helix::ScopedLanguage ru("ru");

    // Guard the setup: with no pack loaded lv_tr() returns the English tag, and
    // the assertions below would pass vacuously against English.
    const std::string frame = lv_tr("No filament");
    REQUIRE(frame != "No filament");

    // The prefix ("Шлюз 3") and the frame must read as one locale — an English
    // tail after a translated prefix is the mixed-script failure mode.
    const std::string msg = AmsErrorHelper::slot_not_available(ui::LaneNoun::Gate, 2).user_msg;
    CHECK(msg == std::string(lv_tr("Gate")) + " 3: " + frame);
    CHECK(msg.find("empty") == std::string::npos);

    const std::string suggestion =
        AmsErrorHelper::slot_not_available(ui::LaneNoun::Gate, 2).suggestion;
    REQUIRE(suggestion != "Load filament first");
    CHECK(suggestion == std::string(lv_tr("Load filament first")));
}

TEST_CASE("the mock backend reports a bad index without deadlocking", "[ams][numbering]") {
    // AmsBackendMock is the one backend whose noun comes from state mutex_
    // protects, and every operation already holds mutex_ when it rejects an
    // index. mutex_ is not recursive, so this call returning at all is half the
    // assertion.
    AmsBackendMock mock(4);
    REQUIRE(mock.get_type() == AmsType::HAPPY_HARE); // the mock's default persona
    const auto err = helix::test::apply_edit(mock, 9, helix::SlotInfo{});
    CHECK(err.result == AmsResult::INVALID_SLOT);
    CHECK(err.user_msg == "Gate: Invalid number");
}
