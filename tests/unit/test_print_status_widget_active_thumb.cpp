// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_widget_active_thumb.cpp
 * @brief The active-print thumbnail write must escape the queue batch and stand
 *        down while the card is off the active screen.
 *
 * `print_thumbnail_path` is published from the main thread inside an
 * `UpdateQueue::process_pending()` batch, and `lv_image_set_src` cascades
 * `update_align` -> `lv_obj_update_layout` up to the page grid. The idle sibling
 * (`reset_print_card_to_idle`) carries both defenses; these cases pin the same two properties on
 * the active path:
 *
 *   1. nothing is written during the batch: the write lands on the next LVGL
 *      tick, via lv_async_call;
 *   2. once the card's subtree has been reparented onto lv_layer_top() (the
 *      shape populate_page's safe_clean_children() leaves behind), the write is
 *      skipped rather than relayouting a condemned tree (#1001).
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/print_status_widget_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_widget.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Real, distinct assets. Neither is benchy_thumbnail_white.png, which is both
// the XML's authored src and the no-thumbnail placeholder — using it would make
// "written" indistinguishable from "never touched".
constexpr const char* kThumbA = "A:assets/images/printer_200.png";
constexpr const char* kThumbB = "A:assets/images/printer_400.png";

lv_obj_t* make_print_status(lv_obj_t* parent) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "panel_widget_print_status", nullptr));
}

std::string active_thumb_src(lv_obj_t* comp) {
    lv_obj_t* img = lv_obj_find_by_name(comp, "ps_active_thumb_top");
    REQUIRE(img != nullptr);
    const void* src = lv_image_get_src(img);
    return src ? std::string(static_cast<const char*>(src)) : std::string();
}

/// A print status card attached to the test screen.
class ActiveCardFixture : public LVGLUITestFixture {
  public:
    ActiveCardFixture() : widget(PrintStatusWidget::kWidgetId) {
        comp = make_print_status(test_screen());
        REQUIRE(comp != nullptr);
        widget.attach(comp, test_screen());
    }

    /// The active thumbnail exists only while a print holds the machine.
    void start_printing() {
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        process_lvgl(10);
        process_lvgl(30);
    }

    void publish(const char* file, const char* thumb) {
        get_printer_state().print_state().set_print_thumbnail(file, thumb);
        helix::ui::UpdateQueue::instance().drain();
    }

    PrintStatusWidget widget;
    lv_obj_t* comp = nullptr;
};

} // namespace

TEST_CASE_METHOD(ActiveCardFixture, "print_status active thumbnail write escapes the queue batch",
                 "[print_status][panel_widget][thumbnail]") {
    start_printing();
    // Both publishes land before the tick: the apply queued for A must not put A back over B.
    get_printer_state().print_state().set_print_thumbnail("a.gcode", kThumbA);
    publish("b.gcode", kThumbB);
    // Still inside what a real publish would call the batch.
    CHECK(active_thumb_src(comp) != kThumbA);
    CHECK(active_thumb_src(comp) != kThumbB);

    process_lvgl(30);
    CHECK(active_thumb_src(comp) == kThumbB);
}

TEST_CASE_METHOD(ActiveCardFixture,
                 "print_status active thumbnail is skipped while the card is off-screen",
                 "[print_status][panel_widget][thumbnail]") {
    start_printing();
    publish("a.gcode", kThumbA);
    process_lvgl(30);
    CHECK(active_thumb_src(comp) == kThumbA);

    // safe_clean_children() parks condemned subtrees on lv_layer_top() until the next
    // async tick, exactly where a queued thumbnail can still land.
    lv_obj_set_parent(comp, lv_layer_top());
    publish("b.gcode", kThumbB);
    process_lvgl(30);
    CHECK(active_thumb_src(comp) == kThumbA);

    lv_obj_set_parent(comp, test_screen());
    process_lvgl(30);
}

TEST_CASE_METHOD(ActiveCardFixture,
                 "print_status active thumbnail: publishes coalesce, detach cancels the apply",
                 "[print_status][panel_widget][thumbnail]") {
    start_printing();
    CHECK_FALSE(PrintStatusWidgetTestAccess::active_apply_pending(widget));
    get_printer_state().print_state().set_print_thumbnail("a.gcode", kThumbA);
    publish("b.gcode", kThumbB);
    CHECK(PrintStatusWidgetTestAccess::active_apply_pending(widget));

    widget.detach();
    CHECK_FALSE(PrintStatusWidgetTestAccess::active_apply_pending(widget));
    process_lvgl(30);
    CHECK(active_thumb_src(comp) != kThumbA);
    CHECK(active_thumb_src(comp) != kThumbB);
}

TEST_CASE_METHOD(ActiveCardFixture,
                 "print_status shows no picture for a print without a thumbnail (#2057)",
                 "[print_status][panel_widget][thumbnail]") {
    // A tall Cell: the picture above the column has room.
    lv_obj_set_size(comp, 240, 420);
    widget.notify_size_changed(5, 8, 240, 420);
    start_printing();
    REQUIRE(widget.verdict().rung == SizeRung::Cell);
    REQUIRE(widget.verdict().show_thumb);

    const auto hidden = [this] {
        lv_obj_t* img = lv_obj_find_by_name(comp, "ps_active_thumb_top");
        REQUIRE(img != nullptr);
        return lv_obj_is_hidden(img);
    };
    publish("plain.gcode", PrinterPrintState::no_thumbnail_placeholder());
    process_lvgl(30);
    CHECK(hidden());

    publish("a.gcode", kThumbA);
    process_lvgl(30);
    CHECK_FALSE(hidden());

    widget.detach();
}
