// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The head picker's row text and batch sift. Which rows it offers is
// decide_head_picker_rows() (test_filament_action_set.cpp).

#include "ui_batch_filament_modal.h"

#include "ams_backend_mock.h"
#include "lvgl.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::BatchFilamentModal;
using helix::ui::HeadPickRow;

TEST_CASE("BatchFilamentModal row label claims only what the sensor knows", "[ams][batch]") {
    using helix::ui::LaneNoun;
    struct Row {
        LaneNoun noun;
        int lane;
        const char* material;
        std::optional<bool> present;
        bool at_toolhead;
        std::string label;
    };
    const Row rows[] = {
        {LaneNoun::Feeder, 0, "PETG", true, true,
         std::string("Feeder 1 (PETG - ") + lv_tr("loaded") + ")"},
        {LaneNoun::Feeder, 1, "PLA", true, false,
         std::string("Feeder 2 (PLA - ") + lv_tr("ready to load") + ")"},
        {LaneNoun::Feeder, 2, "", false, false, std::string("Feeder 3 (") + lv_tr("Empty") + ")"},
        {LaneNoun::Feeder, 3, "", std::nullopt, false, "Feeder 4"},
        // At the toolhead reads loaded whatever the sensor says.
        {LaneNoun::Slot, 0, "PLA", std::nullopt, true,
         std::string("Slot 1 (PLA - ") + lv_tr("loaded") + ")"},
        {LaneNoun::Slot, 0, "PLA", false, false,
         std::string("Slot 1 (PLA - ") + lv_tr("empty") + ")"},
        {LaneNoun::Slot, 0, "PLA", std::nullopt, false, "Slot 1 (PLA)"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.label);
        helix::SlotInfo info;
        info.material = row.material;
        CHECK(BatchFilamentModal::row_label(row.noun, row.lane, info, row.present,
                                            row.at_toolhead) == row.label);
    }
}

TEST_CASE("BatchFilamentModal offers All only when every row fits the cap", "[ams][batch]") {
    CHECK(BatchFilamentModal::show_select_all(6, 0, false));
    CHECK(BatchFilamentModal::show_select_all(6, 6, false));
    CHECK_FALSE(BatchFilamentModal::show_select_all(6, 4, false));
    CHECK_FALSE(BatchFilamentModal::show_select_all(1, 0, false));
    CHECK_FALSE(BatchFilamentModal::show_select_all(6, 0, true));
}

TEST_CASE("BatchFilamentModal sifts eligible slots and names the first refusal", "[ams][batch]") {
    using E = helix::AmsBackend::FilamentOpEligibility;
    const std::vector<E> per_slot = {E::Eligible, E::Empty, E::Eligible, E::Busy};

    SECTION("eligible slots keep their order; the first refusal is named") {
        const auto sift = BatchFilamentModal::sift_eligible({0, 1, 2, 3}, per_slot);
        CHECK(sift.eligible == std::vector<int>{0, 2});
        CHECK(sift.dropped == 1);
        CHECK(sift.drop_reason == E::Empty);
    }
    SECTION("nothing selected that is refused: nothing dropped") {
        const auto sift = BatchFilamentModal::sift_eligible({0, 2}, per_slot);
        CHECK(sift.eligible == std::vector<int>{0, 2});
        CHECK(sift.dropped == -1);
    }
    SECTION("a slot past the eligibility table is dropped without reading it") {
        // total_slots can shrink between the picker opening and the press.
        const auto sift = BatchFilamentModal::sift_eligible({0, 4, 5}, per_slot);
        CHECK(sift.eligible == std::vector<int>{0});
        CHECK(sift.dropped == -1); // no reason exists for an undescribable slot
    }
}

TEST_CASE("Head picker row label names the head by its badge, its slot and why it is disabled",
          "[ams][batch]") {
    using helix::ui::LaneNoun;
    const helix::AmsBackendMock backend(8);
    BatchFilamentModal::HeadRowText text;
    text.slot_noun = LaneNoun::Slot;
    text.head = 1;
    text.slot = 4;

    text.show_slot = true;
    CHECK(BatchFilamentModal::head_row_label(backend, text) == "2 \u00b7 Slot 5");
    text.show_slot = false;
    CHECK(BatchFilamentModal::head_row_label(backend, text) == "2");

    // A disabled row says why instead of what it holds.
    text.info.material = "PLA";
    text.show_slot = true;
    text.reason = "Assign a slot first";
    CHECK(BatchFilamentModal::head_row_label(backend, text) ==
          "2 \u00b7 Slot 5 (Assign a slot first)");
}

TEST_CASE("Head picker: a chosen lane row loads that lane alone", "[ams][batch]") {
    // Head 0 offers two lanes; head 1 its own source. Keys name rows, so
    // picking the second lane loads it and not its sibling.
    std::vector<HeadPickRow> rows(3);
    rows[0] = {.head = 0, .slot = 3, .enabled = true, .lane_choice = true};
    rows[1] = {.head = 0, .slot = 4, .enabled = true, .lane_choice = true};
    rows[2] = {.head = 1, .slot = 6, .enabled = true};
    const auto chosen = BatchFilamentModal::chosen_rows(rows, {"1", "2"});
    REQUIRE(chosen.size() == 2);
    CHECK(chosen[0].slot == 4);
    CHECK(chosen[1].slot == 6);
    // Two lanes of one head never both run: the first picked stands.
    const auto both = BatchFilamentModal::chosen_rows(rows, {"0", "1"});
    REQUIRE(both.size() == 1);
    CHECK(both[0].slot == 3);
}
