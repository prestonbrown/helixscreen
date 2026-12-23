// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_lane_state.cpp
 * @brief The AMS lane classifier, and the lane_state subject on the single-slot update path.
 *
 * Three base states. Loaded-ness and error-ness are NOT here — they ride their
 * own subjects and are applied by the chrome, because a blocked lane still has
 * filament and an active lane is still Present.
 */

#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_lane_state.h"
#include "ams_state.h"

#include "../catch_amalgamated.hpp"

using helix::AmsBackendMock;
using helix::AmsState;
using helix::SlotInfo;
using helix::SlotStatus;
using helix::ui::kAssumedFillLevel;
using helix::ui::lane_fill_level;
using helix::ui::lane_has_identity;
using helix::ui::LaneState;

TEST_CASE("Any one identity field retains the lane", "[ams][lane_state]") {
    struct Row {
        const char* name;
        SlotInfo slot;
        bool identity;
    };
    auto with = [](auto set) {
        SlotInfo s;
        set(s);
        return s;
    };
    const Row rows[] = {
        {"nothing set", SlotInfo{}, false},
        {"spoolman id", with([](SlotInfo& s) { s.spoolman_id = 7; }), true},
        {"registry spool", with([](SlotInfo& s) { s.local_spool_id = 7; }), true},
        {"material", with([](SlotInfo& s) { s.material = "PLA"; }), true},
        {"brand", with([](SlotInfo& s) { s.brand = "Polymaker"; }), true},
        {"spool name", with([](SlotInfo& s) { s.spool_name = "Galaxy Black #3"; }), true},
        {"spoolman id zero", with([](SlotInfo& s) { s.spoolman_id = 0; }), false},
        {"spoolman id negative", with([](SlotInfo& s) { s.spoolman_id = -1; }), false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(lane_has_identity(row.slot) == row.identity);
    }
}

TEST_CASE("Fill level: tracked ratio, else the assumed constant", "[ams][lane_state][fill]") {
    struct Row {
        const char* name;
        SlotStatus status;
        const char* material;
        float total;
        float remaining;
        float fill;
    };
    const Row rows[] = {
        {"tracked", SlotStatus::AVAILABLE, "", 1000.0f, 250.0f, 0.25f},
        {"present, no weights", SlotStatus::AVAILABLE, "PETG", 0.0f, 0.0f, kAssumedFillLevel},
        // The whole cell is ghosted, so the last known fill stays (#1071).
        {"ghosted", SlotStatus::EMPTY, "PETG", 1000.0f, 600.0f, 0.6f},
        {"ghosted, no weights", SlotStatus::EMPTY, "PETG", 0.0f, 0.0f, kAssumedFillLevel},
        {"unassigned empty", SlotStatus::EMPTY, "", 0.0f, 0.0f, 0.0f},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SlotInfo s;
        s.status = row.status;
        s.material = row.material;
        if (row.total > 0) {
            s.total_weight_g = row.total;
            s.remaining_weight_g = row.remaining;
        }
        CHECK(lane_fill_level(s) == Catch::Approx(row.fill));
    }
}

TEST_CASE_METHOD(XMLTestFixture, "lane_state follows the single-slot update path",
                 "[ams][lane_state][subject]") {
    // update_slot() is the fast path a SLOT_CHANGED event takes, with no full sync behind it.
    auto owned = std::make_unique<AmsBackendMock>(4);
    owned->set_operation_delay(0);
    auto* mock = owned.get();
    AmsState::instance().set_backend(std::move(owned));

    {
        SlotInfo i0 = mock->get_slot_info(0);
        i0.material = "PLA";
        REQUIRE(helix::test::apply_edit(*mock, 0, i0).success());
        mock->force_slot_status(0, SlotStatus::AVAILABLE);
    }

    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    // Drain the sync apply_edit() queued, so only update_slot() writes below.
    process_lvgl(20);

    lv_subject_t* lane = AmsState::instance().get_slot_lane_state_subject(0);
    REQUIRE(lane != nullptr);
    REQUIRE(static_cast<helix::ui::LaneState>(lv_subject_get_int(lane)) ==
            helix::ui::LaneState::Present);

    // Eject, keeping the identity. force_slot_status() emits no event.
    mock->force_slot_status(0, SlotStatus::EMPTY);
    AmsState::instance().update_slot(0);

    CHECK(static_cast<helix::ui::LaneState>(lv_subject_get_int(lane)) ==
          helix::ui::LaneState::Ghosted);
    CHECK(lv_subject_get_int(AmsState::instance().get_slot_status_subject(0)) ==
          static_cast<int>(SlotStatus::EMPTY));

    AmsState::instance().clear_backends();
}
