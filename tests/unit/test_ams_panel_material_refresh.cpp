// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_panel_material_refresh.cpp
 * @brief A built AmsPanel follows a backend change the color observer does not see: a lane's
 * material alone (#981, #1065), and an idle lane unloading under its path tube (#1045).
 */

#include "ui_ams_slot.h"
#include "ui_filament_path_canvas.h"
#include "ui_panel_ams.h"

#include "../test_fixtures.h"
#include "ams_state.h"
#include "ams_types.h"
#include "test_helpers/afc_wire.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Read slot 0's material-label text: the first slot widget's own label, wherever
// the unit view has placed it.
std::string slot0_material_text(AmsPanel& panel) {
    lv_obj_t* slot_grid = lv_obj_find_by_name(panel.get_panel(), "slot_grid");
    REQUIRE(slot_grid != nullptr);
    REQUIRE(lv_obj_get_child_count(slot_grid) > 0);
    lv_obj_t* material_label = ui_ams_slot_get_material_label(lv_obj_get_child(slot_grid, 0));
    REQUIRE(material_label != nullptr);
    return std::string(lv_label_get_text(material_label));
}

/// AFC reports a new material for lane 1, its color unchanged.
template <typename Afc> void report_lane1_material(Afc& afc, const char* material) {
    afc.fire_status({{"AFC_stepper lane1", {{"material", material}}}});
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "AmsPanel redraws a material-only change and an unloaded lane",
                 "[ui_integration][ams][regression][981][1065]") {
    constexpr int kIdleSlot = 1;
    AmsState::instance().init_subjects(true); // before XML creation so bindings resolve
    // Lane 1 is in the toolhead and holds PLA; lanes 2 to 4 are loaded and idle.
    helix::test::RegisteredAfc<> afc;
    auto* backend = &*afc;
    AmsState::instance().sync_from_backend();

    ensure_ams_widgets_registered();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate(); // a shown panel builds its slots
    lv_obj_update_layout(test_screen());
    process_lvgl(50);
    panel.refresh_slots();
    process_lvgl(20);
    REQUIRE(slot0_material_text(panel) == "PLA");

    // Shown: the sync alone redraws the label.
    report_lane1_material(*backend, "PETG");
    AmsState::instance().sync_from_backend();
    process_lvgl(20);
    CHECK(slot0_material_text(panel) == "PETG");

    // Hidden, then reopened.
    panel.on_deactivate(DeactivateReason::NavigateAway);
    report_lane1_material(*backend, "ABS");
    AmsState::instance().sync_from_backend();
    process_lvgl(20);
    panel.on_activate();
    process_lvgl(20);
    CHECK(slot0_material_text(panel) == "ABS");

    lv_obj_t* canvas = lv_obj_find_by_name(panel.get_panel(), "path_canvas");
    REQUIRE(canvas != nullptr);
    REQUIRE(ui_filament_path_canvas_get_slot_filament(canvas, kIdleSlot) !=
            static_cast<int>(PathSegment::NONE));
    backend->fire_status({{"AFC_stepper lane2",
                           {{"load", false},
                            {"prep", false},
                            {"status", "None"},
                            {"filament_status", "Not Ready"}}}});
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_slots_version();
    REQUIRE(backend->get_slot_filament_segment(kIdleSlot) == PathSegment::NONE);
    panel.refresh_slots();
    process_lvgl(20);
    CHECK(ui_filament_path_canvas_get_slot_filament(canvas, kIdleSlot) ==
          static_cast<int>(PathSegment::NONE));

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
}

TEST_CASE_METHOD(XMLTestFixture, "AmsPanel activation builds its slots once",
                 "[ui_integration][ams]") {
    AmsState::instance().init_subjects(true);
    helix::test::RegisteredAfc<> afc;
    AmsState::instance().sync_from_backend();

    ensure_ams_widgets_registered();

    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    // Activated before the queue drains, as a push activates a freshly built panel.
    panel.setup(panel_obj, test_screen());
    panel.on_activate();
    lv_obj_t* slot_grid = lv_obj_find_by_name(panel.get_panel(), "slot_grid");
    REQUIRE(slot_grid != nullptr);
    lv_obj_t* first_slot = lv_obj_get_child(slot_grid, 0);
    REQUIRE(first_slot != nullptr);
    bool rebuilt = false;
    lv_obj_add_event_cb(
        first_slot, [](lv_event_t* e) { *static_cast<bool*>(lv_event_get_user_data(e)) = true; },
        LV_EVENT_DELETE, &rebuilt);

    // The slot-count observer's first notification is still queued, and carries
    // the count on_activate() just built for.
    process_lvgl(50);
    CHECK_FALSE(rebuilt);

    // A count that bounces back before the queued rebuild runs leaves the slots alone.
    lv_subject_t* count = AmsState::instance().get_slot_count_subject();
    lv_subject_set_int(count, 5);
    lv_subject_set_int(count, 4);
    process_lvgl(50);
    CHECK_FALSE(rebuilt);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
}
