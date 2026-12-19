// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_card_view.h"
#include "ui_print_select_list_view.h"
#include "ui_spool_canvas.h"
#include "ui_spoolman_list_view.h"

#include "../../src/ui/filament/ui_spool_canvas_internal.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"

#include <string>
#include <type_traits>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

// The only non-mirroring assertion from the deleted "constants are reasonable"
// case: the pool must outnumber the buffer rows above and below the viewport or
// virtualization has nothing left to show. Compile-time, so it costs nothing.
static_assert(SpoolmanListView::kPoolSize > SpoolmanListView::kBufferRows * 2,
              "pool must be larger than the buffer above + below the viewport");

// Unit Tests (LVGLTestFixture - minimal LVGL, no XML)

TEST_CASE_METHOD(LVGLTestFixture, "SpoolmanListView - setup with null container",
                 "[spoolman_list_view]") {
    SpoolmanListView view;
    REQUIRE(view.setup(nullptr) == false);
    REQUIRE(view.is_initialized() == false);
}

TEST_CASE_METHOD(LVGLTestFixture, "SpoolmanListView - setup with valid container",
                 "[spoolman_list_view]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    REQUIRE(view.setup(container) == true);
    REQUIRE(view.container() == container);
}

TEST_CASE_METHOD(LVGLTestFixture, "SpoolmanListView - cleanup is safe to call twice",
                 "[spoolman_list_view]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    view.setup(container);
    view.cleanup();
    view.cleanup(); // Should not crash
    REQUIRE(view.is_initialized() == false);
    REQUIRE(view.container() == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "SpoolmanListView - cleanup without setup",
                 "[spoolman_list_view]") {
    SpoolmanListView view;
    view.cleanup(); // Should not crash
    REQUIRE(view.is_initialized() == false);
}

// Deleted: four "should not crash" cases that asserted nothing AND could not
// reach anything. Under the plain LVGLTestFixture there is no XML registration,
// so lv_xml_create("spoolman_spool_row") fails, pool_ stays empty, and
// populate/update_visible/refresh_content/update_active_indicators all take the
// pool_.empty() early return (src/ui/filament/ui_spoolman_list_view.cpp:295 and friends).
// The XML-backed cases below cover the same calls for real.

// Integration Tests (LVGLUITestFixture - full XML component registration)

static std::vector<SpoolInfo> make_test_spools(int count) {
    std::vector<SpoolInfo> spools;
    spools.reserve(count);
    for (int i = 0; i < count; i++) {
        SpoolInfo s;
        s.id = i + 1;
        s.vendor = "TestVendor";
        s.material = (i % 2 == 0) ? "PLA" : "PETG";
        s.filament_name = "Color " + std::to_string(i + 1);
        s.color_hex = "#808080";
        s.initial_weight_g = 1000.0;
        s.remaining_weight_g = 1000.0 - (i * 50.0);
        spools.push_back(s);
    }
    return spools;
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "SpoolmanListView - the pool builds only the rows the visible window needs",
                 "[spoolman_list_view][ui_integration]") {
    const int count = GENERATE(5, 50);
    CAPTURE(count);
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    auto spools = make_test_spools(count);
    view.populate(spools, 1);
    process_lvgl(50);

    REQUIRE(view.is_initialized());
    // Five spools fit the viewport: one row each. Fifty need a viewport's worth plus the
    // buffer rows below it, well short of the pool's ceiling.
    if (count == 5) {
        REQUIRE(view.pool_size() == 5);
    } else {
        REQUIRE(view.pool_size() > 5);
        REQUIRE(view.pool_size() < static_cast<size_t>(SpoolmanListView::kPoolSize));
    }
}

/// Find the visible pool row currently showing @p spool_id.
///
/// configure_row() stores the spool id in the row's user_data
/// (src/ui/filament/ui_spoolman_list_view.cpp:174) — the same handle the XML click
/// callback reads — so this is the production lookup, not a test-only backdoor.
/// Returns nullptr when the id is outside the virtualized window.
static lv_obj_t* find_row_for_spool(lv_obj_t* container, int spool_id) {
    lv_obj_t* found = nullptr;
    const uint32_t count = lv_obj_get_child_count(container);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* child = lv_obj_get_child(container, i);
        if (lv_obj_is_hidden(child)) {
            continue; // recycled slot not currently showing anything
        }
        if (static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(child))) == spool_id) {
            REQUIRE(found == nullptr); // one visible row per spool, never two
            found = child;
        }
    }
    return found;
}

TEST_CASE_METHOD(LVGLUITestFixture, "SpoolmanListView - an 8-digit spool color keeps its hue",
                 "[spoolman_list_view][ui_integration][color]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    // #RRGGBBAA, as slicers and Spoolman's multi-color entries write it.
    auto spools = make_test_spools(1);
    spools[0].color_hex = "#FF0000FF";
    view.populate(spools, 0);
    process_lvgl(50);

    lv_obj_t* row = find_row_for_spool(container, 1);
    REQUIRE(row != nullptr);
    lv_obj_t* canvas = lv_obj_find_by_name(row, "spool_canvas");
    REQUIRE(canvas != nullptr);
    REQUIRE((lv_color_to_u32(ui_spool_canvas_get_color(canvas)) & 0xFFFFFF) == 0xFF0000);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "SpoolmanListView - a translucent spool's row draws translucent",
                 "[spoolman_list_view][ui_integration][color][translucent]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    auto spools = make_test_spools(2);
    spools[0].color_hex = "#E8E8FF80";
    spools[1].color_hex = "#2266AA";
    view.populate(spools, 0);
    process_lvgl(50);

    const auto translucent = [&](int id) {
        lv_obj_t* row = find_row_for_spool(container, id);
        REQUIRE(row != nullptr);
        lv_obj_t* canvas = lv_obj_find_by_name(row, "spool_canvas");
        REQUIRE(canvas != nullptr);
        REQUIRE(helix::ui::spool_canvas_data(canvas) != nullptr);
        return helix::ui::spool_canvas_data(canvas)->translucent;
    };
    CHECK(translucent(spools[0].id));
    CHECK_FALSE(translucent(spools[1].id));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "SpoolmanListView - a spool with an unknown remaining weight draws full",
                 "[spoolman_list_view][ui_integration][local_spools]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    auto spools = make_test_spools(2);
    spools[0].remaining_weight_g = SpoolInfo::kRemainingUnknown;
    spools[1].remaining_weight_g = 250.0;
    view.populate(spools, 0);
    process_lvgl(50);

    const auto fill = [&](int id) {
        lv_obj_t* row = find_row_for_spool(container, id);
        REQUIRE(row != nullptr);
        lv_obj_t* canvas = lv_obj_find_by_name(row, "spool_canvas");
        REQUIRE(canvas != nullptr);
        return ui_spool_canvas_get_fill_level(canvas);
    };
    CHECK(fill(spools[0].id) == Catch::Approx(1.0f));
    CHECK(fill(spools[1].id) == Catch::Approx(0.25f));
}

TEST_CASE_METHOD(LVGLUITestFixture, "SpoolmanListView - active indicator moves to the new spool",
                 "[spoolman_list_view][ui_integration]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    auto spools = make_test_spools(10);
    view.populate(spools, 1);
    process_lvgl(50);
    REQUIRE(view.is_initialized() == true);

    // Spool 1 owns the marker to begin with, so the assertions after the switch
    // also pin that the OLD row gets cleared rather than just the new one set.
    lv_obj_t* first_row = find_row_for_spool(container, 1);
    REQUIRE(first_row != nullptr);
    REQUIRE(lv_obj_has_state(first_row, LV_STATE_CHECKED));

    view.update_active_indicators(spools, 5);
    process_lvgl(50);

    lv_obj_t* active_row = find_row_for_spool(container, 5);
    REQUIRE(active_row != nullptr);
    lv_obj_t* active_marker = lv_obj_find_by_name(active_row, "active_indicator");
    REQUIRE(active_marker != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(active_marker));
    REQUIRE(lv_obj_has_state(active_row, LV_STATE_CHECKED));

    for (int id : {1, 2, 3, 4, 6, 7, 8, 9, 10}) {
        INFO("spool id: " << id);
        lv_obj_t* row = find_row_for_spool(container, id);
        if (row == nullptr) {
            continue; // scrolled outside the virtualized window
        }
        lv_obj_t* marker = lv_obj_find_by_name(row, "active_indicator");
        REQUIRE(marker != nullptr);
        REQUIRE(lv_obj_is_hidden(marker));
        REQUIRE_FALSE(lv_obj_has_state(row, LV_STATE_CHECKED));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "SpoolmanListView - refresh_content rewrites the row labels",
                 "[spoolman_list_view][ui_integration]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    auto spools = make_test_spools(10);
    view.populate(spools, 1);
    process_lvgl(50);
    REQUIRE(view.is_initialized() == true);

    lv_obj_t* row = find_row_for_spool(container, 1);
    REQUIRE(row != nullptr);
    lv_obj_t* weight_label = lv_obj_find_by_name(row, "weight_text");
    REQUIRE(weight_label != nullptr);

    // Asserting the pre-refresh text is what makes the post-refresh assertion
    // mean something: it proves refresh_content changed the label rather than
    // the label having read "42 g" all along.
    REQUIRE(std::string(lv_label_get_text(weight_label)) == "1000 g");

    spools[0].remaining_weight_g = 42.0;
    view.refresh_content(spools, 1);
    process_lvgl(50);

    // Rows are recycled in place, so the label pointer stays valid.
    REQUIRE(std::string(lv_label_get_text(weight_label)) == "42 g");
}

// Container replacement (hot-reload rebuild) — prestonbrown/helixscreen#1396
//
// OverlayBase::rebuild() and PanelBase::rebuild() delete the widget tree and
// re-create it via create() on the SAME panel instance. The list view is a
// member of that panel, so it survives while every pool row and spacer it
// cached dangles. setup() with the fresh container must drop the dead pool.

TEST_CASE_METHOD(LVGLUITestFixture, "SpoolmanListView - container deletion drops the cached pool",
                 "[spoolman_list_view][ui_integration][hot-reload]") {
    SpoolmanListView view;
    lv_obj_t* container_a = lv_obj_create(test_screen());
    lv_obj_set_size(container_a, 400, 600);
    lv_obj_set_scrollable(container_a, true);
    lv_obj_set_flex_flow(container_a, LV_FLEX_FLOW_COLUMN);
    view.setup(container_a);

    auto spools = make_test_spools(10);
    view.populate(spools, 1);
    process_lvgl(50);
    REQUIRE(view.is_initialized() == true);
    const uint32_t children_a = lv_obj_get_child_count(container_a);
    REQUIRE(children_a > 0); // pool rows + spacers live under the container

    // The rebuild path deletes the tree while the owning panel survives.
    lv_obj_delete(container_a);

    // The pool was built under the deleted tree; keeping it means every later
    // populate touches freed widgets (the #1396 SIGSEGV).
    REQUIRE(view.is_initialized() == false);
    REQUIRE(view.container() == nullptr);

    // create() re-runs setup() with the fresh container; populate must build a
    // new pool there rather than reuse the freed rows.
    lv_obj_t* container_b = lv_obj_create(test_screen());
    lv_obj_set_size(container_b, 400, 600);
    lv_obj_set_scrollable(container_b, true);
    lv_obj_set_flex_flow(container_b, LV_FLEX_FLOW_COLUMN);
    view.setup(container_b);
    view.populate(spools, 1);
    process_lvgl(50);

    REQUIRE(view.is_initialized() == true);
    REQUIRE(lv_obj_get_child_count(container_b) == children_a);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "SpoolmanListView - re-setup with the same container keeps the pool",
                 "[spoolman_list_view][ui_integration]") {
    SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);

    auto spools = make_test_spools(10);
    view.populate(spools, 1);
    process_lvgl(50);
    const uint32_t children_before = lv_obj_get_child_count(container);
    REQUIRE(children_before > 0);

    // Deactivate/reactivate keeps the tree alive; setup() must not treat this
    // as a replacement and rebuild a second pool over the first.
    REQUIRE(view.setup(container) == true);
    view.populate(spools, 1);
    process_lvgl(50);

    REQUIRE(view.is_initialized() == true);
    REQUIRE(lv_obj_get_child_count(container) == children_before);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "SpoolmanListView - late deletion of a replaced container keeps the new pool",
                 "[spoolman_list_view][ui_integration][hot-reload]") {
    // OverlayBase::rebuild() frees the old subtree on the DEFERRED path
    // (safe_delete_subtree → safe_delete_deferred), so the old tree's
    // LV_EVENT_DELETE can land one tick AFTER create() has already re-run
    // setup() with the replacement container. That late fire must not wipe
    // the freshly built pool.
    SpoolmanListView view;
    lv_obj_t* container_a = lv_obj_create(test_screen());
    lv_obj_set_size(container_a, 400, 600);
    lv_obj_set_scrollable(container_a, true);
    lv_obj_set_flex_flow(container_a, LV_FLEX_FLOW_COLUMN);
    view.setup(container_a);
    auto spools = make_test_spools(10);
    view.populate(spools, 1);
    process_lvgl(50);

    // Rebuild: setup() gets the replacement container first...
    lv_obj_t* container_b = lv_obj_create(test_screen());
    lv_obj_set_size(container_b, 400, 600);
    lv_obj_set_scrollable(container_b, true);
    lv_obj_set_flex_flow(container_b, LV_FLEX_FLOW_COLUMN);
    view.setup(container_b);
    view.populate(spools, 1);
    process_lvgl(50);
    REQUIRE(view.is_initialized() == true);
    REQUIRE(view.container() == container_b);
    const uint32_t children_b = lv_obj_get_child_count(container_b);
    REQUIRE(children_b > 0);

    // ...and only then does the old subtree's deferred deletion land.
    lv_obj_delete(container_a);
    process_lvgl(50);

    REQUIRE(view.is_initialized() == true);
    REQUIRE(view.container() == container_b);
    REQUIRE(lv_obj_get_child_count(container_b) == children_b);
}

// The PrintSelect views share this fix's contract: their pools die with their
// containers via an LV_EVENT_DELETE net keyed to the instance, so the classes
// must stay non-movable — a move would strand the net on the moved-from
// object. Pinned at compile time in the file that owns the contract test.
static_assert(!std::is_move_constructible_v<helix::ui::PrintSelectCardView>,
              "PrintSelectCardView must stay non-movable (delete-net keys to the instance)");
static_assert(!std::is_move_assignable_v<helix::ui::PrintSelectCardView>,
              "PrintSelectCardView must stay non-movable (delete-net keys to the instance)");
static_assert(!std::is_move_constructible_v<helix::ui::PrintSelectListView>,
              "PrintSelectListView must stay non-movable (delete-net keys to the instance)");
static_assert(!std::is_move_assignable_v<helix::ui::PrintSelectListView>,
              "PrintSelectListView must stay non-movable (delete-net keys to the instance)");
