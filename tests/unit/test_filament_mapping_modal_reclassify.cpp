// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_mapping_modal_reclassify.cpp
 * @brief Hand-picking a lane recomputes both mismatch warnings.
 */

#include "ui_filament_mapping_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_mapping_modal_test_access.h"
#include "core/update_queue.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ToolMapping;
using helix::ui::FilamentMappingModal;
using helix::ui::FilamentSlotPicker;

namespace {

/// LVGLUITestFixture: the modal needs every XML component registered.
struct MappingReclassifyFixture : public LVGLUITestFixture {
    /// One red PLA tool against three lanes: near-black PLA, red PLA and red PETG.
    static void seed(FilamentMappingModal& modal) {
        modal.set_tool_info({{0, 0xE72F1D, "PLA"}});
        modal.set_available_slots({
            {0, 0, 0x080A0D, "PLA", false, -1},  // right material, wrong colour
            {1, 0, 0xE72F1D, "PLA", false, -1},  // the lane the file asked for
            {2, 0, 0xE72F1D, "PETG", false, -1}, // right colour, wrong material
        });

        // Seeded with both warnings standing.
        ToolMapping stale;
        stale.tool_index = 0;
        stale.mapped_slot = 0;
        stale.mapped_backend = 0;
        stale.material_mismatch = true;
        stale.color_mismatch = true;
        modal.set_mappings({stale});
    }

    /// The mappings the modal hands back at OK.
    static std::vector<ToolMapping> pick(FilamentMappingModal& modal,
                                         const FilamentSlotPicker::Selection& selection) {
        std::vector<ToolMapping> out;
        modal.set_on_mappings_updated([&out](std::vector<ToolMapping> m) { out = std::move(m); });
        FilamentMappingModalTestAccess::select_slot(modal, 0, selection);
        FilamentMappingModalTestAccess::ok(modal);
        helix::ui::UpdateQueue::instance().drain();
        return out;
    }
};

} // namespace

// Print start sends a remap only for a pick, and a card refresh re-seeds every row that is not
// one; "Auto" pairs no lane yet, so it has nothing to warn about.
TEST_CASE_METHOD(MappingReclassifyFixture,
                 "A pick comes back at OK as the user's, with both warnings recomputed",
                 "[filament_mapping][modal][color_mismatch][routing]") {
    struct Row {
        const char* name;
        FilamentSlotPicker::Selection pick;
        bool material_mismatch;
        bool color_mismatch;
    };
    const Row row = GENERATE(values<Row>({
        {"the lane the file asked for", {1, 0, false}, false, false},
        {"wrong color", {0, 0, false}, false, true},
        {"wrong material", {2, 0, false}, true, false},
        {"Auto", {-1, -1, true}, false, false},
    }));
    CAPTURE(row.name);

    FilamentMappingModal modal;
    seed(modal);
    REQUIRE(modal.show(test_screen()));

    const auto result = pick(modal, row.pick);
    REQUIRE(result.size() == 1);
    CHECK(result[0].user_picked);
    CHECK(result[0].is_auto == row.pick.is_auto);
    if (!row.pick.is_auto)
        CHECK(result[0].mapped_slot == row.pick.slot_index);
    CHECK(result[0].material_mismatch == row.material_mismatch);
    CHECK(result[0].color_mismatch == row.color_mismatch);
}
