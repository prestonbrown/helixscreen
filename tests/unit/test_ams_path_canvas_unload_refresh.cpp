// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_path_canvas_unload_refresh.cpp
 * @brief Regression test for P2 (#1045) — idle-lane unload leaves stale path tube
 *
 * Bug: AmsPanel::refresh_slots() repainted spool colors but did NOT repaint the
 * filament path canvas. After an idle-lane unload (a non-active slot going EMPTY),
 * the canvas kept the now-empty lane's stale lane→hub tube segment.
 *
 * Fix: refresh_slots() now calls update_path_canvas_from_backend() at the end,
 * which re-reads each slot's PathSegment from the backend via
 * get_slot_filament_segment() and repaints the canvas (clearing tubes for
 * slots that now report PathSegment::NONE).
 *
 * This test builds a REAL AmsPanel (the exact production wiring), draws an
 * idle-lane tube, has AFC report that lane empty, calls the same public
 * refresh_slots() the slots_version observer calls, and asserts the canvas tube
 * is cleared. Without update_path_canvas_from_backend() in refresh_slots(),
 * step 6 fails (tube stays PREP).
 */

#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_endless_spool_arrows.h"
#include "ui_filament_path_canvas.h"
#include "ui_panel_ams.h"
#include "ui_spool_canvas.h"

#include "../test_fixtures.h"
#include "ams_state.h"
#include "ams_types.h"
#include "test_helpers/afc_wire.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(XMLTestFixture,
                 "AmsPanel::refresh_slots clears stale path tube after idle-lane unload",
                 "[ui_integration][ams][regression]") {
    // 1. Install the --test printer's Box Turtle on the production AFC backend BEFORE
    //    building the panel: lane 1 in the toolhead, lanes 2-4 loaded and idle. Lane 2
    //    is our idle lane, so get_slot_filament_segment(1) is not NONE (tube drawn).
    constexpr int kIdleSlot = 1;

    AmsState::instance().init_subjects(true); // before XML creation so bindings resolve
    helix::test::RegisteredAfc<> afc;
    AmsState::instance().sync_from_backend();

    // Sanity: the backend reports a tube for the idle lane before any UI.
    auto* backend = &*afc;
    REQUIRE(backend->get_slot_filament_segment(kIdleSlot) != PathSegment::NONE);

    // 2. Build the real AmsPanel exactly as production does:
    //    register widgets/XML → create ams_panel XML → init_subjects → setup.
    // The production registration itself: a copy of its list here would drift
    // from it (see test_ams_error_modal_autodismiss.cpp).
    ensure_ams_widgets_registered();

    AmsPanel panel(state(), &api());
    panel.init_subjects();

    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);

    panel.setup(panel_obj, test_screen());

    // Lay out + pump so the canvas widget exists and slot grid is measured.
    lv_obj_update_layout(test_screen());
    process_lvgl(50);

    // Populate the canvas from backend state.
    panel.refresh_slots();
    process_lvgl(20);

    // 3. Locate the path canvas; assert the idle lane's tube is drawn.
    //    A null canvas or a NONE segment here means the harness is wrong —
    //    do NOT weaken this; the test must start from a real drawn tube.
    lv_obj_t* canvas = lv_obj_find_by_name(panel.get_panel(), "path_canvas");
    REQUIRE(canvas != nullptr);

    REQUIRE(ui_filament_path_canvas_get_slot_filament(canvas, kIdleSlot) !=
            static_cast<int>(PathSegment::NONE));

    // 4. The idle-lane unload: AFC reports the lane's sensors clear and the lane empty.
    backend->fire_status({{"AFC_stepper lane2",
                           {{"load", false},
                            {"prep", false},
                            {"status", "None"},
                            {"filament_status", "Not Ready"}}}});
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_slots_version();

    // Backend now reports no tube for that lane.
    REQUIRE(backend->get_slot_filament_segment(kIdleSlot) == PathSegment::NONE);

    // 5. Trigger the runtime path — the exact method the slots_version
    //    observer invokes on a per-slot status change.
    panel.refresh_slots();
    process_lvgl(20);

    // 6. THE REGRESSION ASSERTION. Without
    //    update_path_canvas_from_backend() in refresh_slots(), the canvas
    //    keeps the stale PREP tube and this fails.
    REQUIRE(ui_filament_path_canvas_get_slot_filament(canvas, kIdleSlot) ==
            static_cast<int>(PathSegment::NONE));

    // Tear down panel UI before fixture destroys state/subjects.
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
}
