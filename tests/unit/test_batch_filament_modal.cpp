// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The head picker's row text and batch sift. Which rows it offers is
// decide_head_picker_rows() (test_filament_action_set.cpp).

#include "ui_batch_filament_modal.h"

#include "ams_backend_mock.h"
#include "lvgl.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::BatchFilamentModal;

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
