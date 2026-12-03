// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_mini_idle_repaint.cpp
 * @brief A row label given the text it shows, and an AMS slot sync that changed nothing,
 *        repaint nothing.
 *
 * slots_version moves on every backend sync, data changed or not, and each one rebuilds
 * the AMS widget's spool cells.
 */

#include "ui_ams_mini_status.h"
#include "ui_row_text.h"
#include "ui_update_queue.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/invalidation_count.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "lvgl/src/widgets/label/lv_label_private.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::test::invalidations_during;
using helix::ui::UpdateQueue;

TEST_CASE_METHOD(LVGLTestFixture, "set_row_label_text: the text already shown repaints nothing",
                 "[ui_row_text][idle_repaint]") {
    lv_obj_t* row = lv_obj_create(test_screen());
    lv_obj_set_size(row, 200, 40);
    lv_obj_t* label = lv_label_create(row);
    lv_obj_set_name(label, "name");
    helix::ui::set_row_label_text(row, "name", "PLA");

    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", "PLA"); }) ==
          0);
    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", "PETG"); }) >
          0);
    CHECK(std::string(lv_label_get_text(label)) == "PETG");

    SECTION("a translated label equal to the text is still set, dropping its tag") {
        lv_label_set_translation_tag(label, "PETG");
        const std::string shown = lv_label_get_text(label);
        helix::ui::set_row_label_text(row, "name", shown.c_str());
        CHECK(reinterpret_cast<lv_label_t*>(label)->translation_tag == nullptr);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "set_row_label_text: a dotted label given its own text repaints nothing",
                 "[ui_row_text][idle_repaint]") {
    lv_obj_t* row = lv_obj_create(test_screen());
    lv_obj_set_size(row, 200, 40);
    lv_obj_t* label = lv_label_create(row);
    lv_obj_set_name(label, "name");
    lv_obj_set_width(label, 40);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(label,
                      lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN)));
    const char* full = "Polymaker PolyTerra PLA Charcoal Black";
    helix::ui::set_row_label_text(row, "name", full);
    lv_refr_now(nullptr);
    REQUIRE(std::string(lv_label_get_text(label)) != full); // LVGL dotted it in place

    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", full); }) ==
          0);
    // Same visible start, different name: still set.
    const char* other = "Polymaker PolyTerra PLA Cotton White";
    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", other); }) >
          0);
    CHECK(helix::ui::label_text_is(label, other));
    CHECK_FALSE(helix::ui::label_text_is(label, full));
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: a slot sync with nothing changed repaints nothing",
                 "[ams_mini][idle_repaint]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<helix::AmsBackendMock>(3);
    auto* backend = mock.get();
    ams.set_backend(std::move(mock));
    backend->start();
    const char* materials[] = {"PLA", "PETG", "ASA"};
    for (int i = 0; i < 3; ++i) {
        helix::SlotInfo slot = backend->get_slot_info(i);
        slot.status = helix::SlotStatus::AVAILABLE;
        slot.material = materials[i];
        slot.total_weight_g = 1000.0f;
        slot.remaining_weight_g = 300.0f + 200.0f * i;
        helix::test::apply_edit(*backend, i, slot);
    }

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    lv_obj_set_size(w, 260, 120);         // a home tile's box, so the cells are on screen
    ui_ams_mini_status_set_width(w, 260); // the spool view
    UpdateQueue::instance().drain();
    ams.sync_from_backend();
    UpdateQueue::instance().drain();
    lv_obj_t* pct1 = lv_obj_find_by_name(w, "spool_pct_1");
    REQUIRE(pct1 != nullptr);
    lv_obj_update_layout(lv_screen_active());
    REQUIRE(lv_obj_is_visible(pct1));
    const std::string before = lv_label_get_text(pct1);

    // slots_version moves on every backend sync, data changed or not.
    CHECK(invalidations_during(w, [&] { ams.sync_from_backend(); }) == 0);

    // A lane whose weight moved still repaints, through the same path.
    CHECK(invalidations_during(w, [&] {
              helix::SlotInfo slot = backend->get_slot_info(1);
              slot.remaining_weight_g = 450.0f;
              helix::test::apply_edit(*backend, 1, slot);
              ams.sync_from_backend();
          }) > 0);
    CHECK(std::string(lv_label_get_text(pct1)) != before);

    lv_obj_delete(w);
    backend->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}
