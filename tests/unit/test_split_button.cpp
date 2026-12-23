// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_split_button.h"

#include "../test_fixtures.h"
#include "../test_helpers/log_capture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "lvgl/lvgl.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

/// Registers the real ui_split_button widget, so it is built from XML.
class SplitButtonXmlFixture : public XMLTestFixture {
  public:
    SplitButtonXmlFixture() : XMLTestFixture() {
        ui_split_button_init();
    }
};

// ui_split_button_create() defers a label-width computation that reads the widget, and
// a panel teardown can delete the widget first (#980). A freed lv_obj sits in LVGL's own
// pool where no sanitizer sees it, so the checks read the log: the widget-safe guard
// says it skipped, and the body never reports a width.
TEST_CASE_METHOD(SplitButtonXmlFixture,
                 "split_button: deferred label-width callback is safe after widget delete (#980)",
                 "[split_button][crash][980]") {
    const char* attrs[] = {"text", "Preheat", "options", "PLA\nPETG\nABS", nullptr};
    auto* sb = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_split_button", attrs));
    REQUIRE(sb != nullptr);

    // The deferral must still be pending - it is the whole subject of the test.
    // If something drained the queue during create there is nothing left to skip
    // and both checks below would pass vacuously.
    REQUIRE(helix::ui::UpdateQueue::instance().pending_count() > 0);

    // Delete the widget while the label-width deferral is still pending,
    // simulating the panel teardown seen in the crash crumbs.
    lv_obj_delete(sb);

    // Fire both deferral mechanisms: the raw LVGL async queue (unfixed path,
    // pumped via the test-safe handler that fires one-shot lv_async_call timers)
    // and the UpdateQueue (fixed, widget-safe path).
    std::string captured;
    {
        helix::TextLogCapture capture;
        lv_timer_handler_safe();
        helix::ui::UpdateQueue::instance().drain();
        captured = capture.get_captured();
    }

    INFO("captured log:\n" << captured);

    // The guard saw an invalid widget and dropped the callback.
    CHECK(captured.find("Widget-safe guard: widget destroyed") != std::string::npos);

    // ...and the callback body never ran against the freed widget.
    CHECK(captured.find("[ui_split_button] Label width set to") == std::string::npos);
}

TEST_CASE_METHOD(SplitButtonXmlFixture,
                 "split_button: an open dropdown's overlay goes with the widget after a disarm",
                 "[split_button][lifetime]") {
    // The open dropdown puts a click-catching overlay on the screen, outside the
    // widget's own tree, so only the widget's DELETE hook can remove it. A
    // closing modal nulls user_data on every object in its dialog first; the
    // hook must not depend on that slot to find what it owns.
    lv_obj_t* screen = lv_screen_active();
    const uint32_t before = lv_obj_get_child_count(screen);
    const char* attrs[] = {"text", "Preheat", "options", "PLA\nPETG\nABS", nullptr};
    auto* sb = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_split_button", attrs));
    REQUIRE(sb != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    const uint32_t closed_children = lv_obj_get_child_count(screen);
    lv_obj_t* arrow_btn = lv_obj_get_child(sb, 2);
    REQUIRE(arrow_btn != nullptr);
    lv_obj_send_event(arrow_btn, LV_EVENT_CLICKED, nullptr);
    REQUIRE(lv_obj_get_child_count(screen) > closed_children);

    std::vector<lv_obj_t*> tree{sb};
    for (size_t i = 0; i < tree.size(); ++i) {
        lv_obj_set_user_data(tree[i], nullptr);
        for (uint32_t c = 0; c < lv_obj_get_child_count(tree[i]); ++c) {
            tree.push_back(lv_obj_get_child(tree[i], c));
        }
    }
    lv_obj_delete(sb);
    CHECK(lv_obj_get_child_count(screen) == before);
}
