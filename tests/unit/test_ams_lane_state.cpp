// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_lane_state.cpp
 * @brief The AMS lane classifier (pure).
 *
 * Three base states. Loaded-ness and error-ness are NOT here — they ride their
 * own subjects and are applied by the chrome, because a blocked lane still has
 * filament and an active lane is still Present.
 */

#include "ams_lane_state.h"

#include "../catch_amalgamated.hpp"

using helix::SlotInfo;
using helix::SlotStatus;

using helix::ui::classify_lane;
using helix::ui::kAssumedFillLevel;
using helix::ui::lane_fill_level;
using helix::ui::lane_has_identity;
using helix::ui::LaneState;

TEST_CASE("Lane classification is exhaustively pinned", "[ams][lane_state]") {
    constexpr auto Present = LaneState::Present;
    constexpr auto Ghosted = LaneState::Ghosted;
    constexpr auto Empty = LaneState::Empty;
    struct Row {
        SlotStatus status;
        LaneState bare, identity, weights, both;
    };
    const Row rows[] = {
        {SlotStatus::UNKNOWN, Empty, Ghosted, Ghosted, Ghosted},
        {SlotStatus::EMPTY, Empty, Ghosted, Empty, Ghosted},
        {SlotStatus::AVAILABLE, Present, Present, Present, Present},
        {SlotStatus::LOADED, Present, Present, Present, Present},
        {SlotStatus::BLOCKED, Present, Present, Present, Present},
        {SlotStatus::FROM_BUFFER, Present, Present, Present, Present},
    };
    for (const auto& row : rows) {
        for (bool identity : {false, true}) {
            for (bool weights : {false, true}) {
                CAPTURE(static_cast<int>(row.status), identity, weights);
                const LaneState expected = identity ? (weights ? row.both : row.identity)
                                                    : (weights ? row.weights : row.bare);
                CHECK(classify_lane(row.status, identity, weights) == expected);
                // The SlotInfo overload reads the same signals off the slot.
                SlotInfo s;
                s.status = row.status;
                s.material = identity ? "PLA" : "";
                s.total_weight_g = weights ? 1000.0f : 0.0f;
                CHECK(classify_lane(s) == expected);
            }
        }
    }
}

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
