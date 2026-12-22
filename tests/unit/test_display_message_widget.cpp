// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_message_widget.cpp
 * @brief The display-message home widget (#1125): the wrap/scroll/icon decision, and
 * the bound outcome against the real fonts and XML.
 *
 * Boxes are tile sizes from a live grid: 114x54 (1x0.5), 234x54 (2x0.5), 234x113 (2x1)
 * and 474x113 (4x1) at 800x480, and 70x64 (1x1) at 480x272.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "core/update_queue.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/display_message_layout.h"
#include "src/ui/panel_widgets/display_message_widget.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE("display_message layout: lines, fit and icon follow the box",
          "[display_message][layout]") {
    struct Row {
        int width, height, line_height;
        bool fits, multiline, icon;
    };
    // A 24x24 icon, gap 8, and at least 80 of text.
    const Row rows[] = {
        {200, 19, 20, false, false, false}, {200, 20, 20, true, false, false},
        {200, 39, 20, true, false, true},   {200, 40, 20, true, true, true},
        {0, 40, 20, false, true, false},    {200, 40, 0, false, false, true},
        {111, 40, 20, true, true, false},   {112, 40, 20, true, true, true},
        {400, 23, 20, true, false, false},  {400, 24, 20, true, false, true},
    };
    for (const Row& row : rows) {
        CAPTURE(row.width, row.height, row.line_height);
        DisplayMessageInput in;
        in.content_w = row.width;
        in.content_h = row.height;
        in.line_h = row.line_height;
        in.icon_w = 24;
        in.icon_h = 24;
        in.gap = 8;
        in.min_text_w = 80;
        const auto out = decide_display_message_layout(in);
        CHECK(out.fits == row.fits);
        if (row.fits) {
            CHECK(out.multiline == row.multiline);
            CHECK(out.show_icon == row.icon);
        } else if (row.line_height == 0) {
            CHECK_FALSE(out.multiline);
        }
    }
}

namespace {

struct DisplayMessageFixture : public LVGLUITestFixture {
    DisplayMessageFixture() {
        set_message(nullptr);
    }
    ~DisplayMessageFixture() override {
        set_message(nullptr);
    }

    void set_message(const char* text) {
        nlohmann::json msg = text ? nlohmann::json(text) : nlohmann::json(nullptr);
        state().update_from_status({{"display_status", {{"message", msg}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

bool hidden(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    return lv_obj_is_hidden(obj);
}

std::string label_text(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    return lv_label_get_text(obj);
}

} // namespace

TEST_CASE_METHOD(DisplayMessageFixture, "display_message: no message shows the placeholder",
                 "[display_message][widget_size]") {
    PanelWidgetHarness<DisplayMessageWidget> h(test_screen(), "display_message");
    h.resize(2, 1, 234, 113);
    CHECK_FALSE(hidden(h.child("display_message_empty")));
    CHECK(hidden(h.child("display_message_line")));
    CHECK(hidden(h.child("display_message_wrapped")));

    set_message("");
    CHECK_FALSE(hidden(h.child("display_message_empty")));
    CHECK(hidden(h.child("display_message_empty_line")));

    set_message("Homing...");
    CHECK(hidden(h.child("display_message_empty")));
    CHECK(hidden(h.child("display_message_empty_line")));
}

TEST_CASE_METHOD(DisplayMessageFixture,
                 "display_message: the placeholder on a one-line tile at 480x272 is one line",
                 "[display_message][widget_size]") {
    helix::test::ScopedBreakpoint bp(UiBreakpoint::Micro);
    PanelWidgetHarness<DisplayMessageWidget> h(test_screen(), "display_message");
    // One cell by half a row at 480x272.
    h.resize(2, 1, 70, 32);
    REQUIRE(subject_int("display_message_widget_multiline") == 0);

    lv_obj_t* placeholder = h.child("display_message_empty_line");
    REQUIRE(placeholder != nullptr);
    CHECK_FALSE(hidden(placeholder));
    CHECK(hidden(h.child("display_message_empty")));
    CHECK(label_text(placeholder) == "No message");
    // Scrolls, or clips where the animations setting is off; never cut to "No mess...".
    const lv_label_long_mode_t mode = lv_label_get_long_mode(placeholder);
    CHECK((mode == LV_LABEL_LONG_MODE_SCROLL_CIRCULAR || mode == LV_LABEL_LONG_MODE_CLIP));
}

TEST_CASE_METHOD(
    DisplayMessageFixture,
    "display_message: the tile's size picks the scrolling or wrapped label and the icon",
    "[display_message][widget_size]") {
    PanelWidgetHarness<DisplayMessageWidget> h(test_screen(), "display_message");
    const char* text = "Heating bed to 60C, then probing the mesh";
    set_message(text);
    struct Row {
        int cols, rows, width, height;
        bool multiline;
        int icon; // -1: not pinned
    };
    const Row rows[] = {
        {2, 1, 234, 54, false, -1},
        {2, 2, 234, 113, true, -1},
        {4, 2, 474, 113, true, 1},
        {1, 1, 60, 113, true, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.width, row.height);
        h.resize(row.cols, row.rows, row.width, row.height);
        CHECK(subject_int("display_message_widget_multiline") == (row.multiline ? 1 : 0));
        lv_obj_t* line = h.child("display_message_line");
        lv_obj_t* wrapped = h.child("display_message_wrapped");
        CHECK(hidden(line) == row.multiline);
        CHECK(hidden(wrapped) == !row.multiline);
        CHECK(hidden(h.child("display_message_empty")));
        if (row.icon >= 0) {
            CHECK(subject_int("display_message_widget_icon") == row.icon);
            CHECK(hidden(h.child("display_message_icon")) == (row.icon == 0));
        }
        if (row.multiline) {
            CHECK(lv_label_get_long_mode(wrapped) == LV_LABEL_LONG_MODE_DOTS);
            // The wrapped text never draws past the tile.
            lv_area_t text_area;
            lv_area_t root_area;
            lv_obj_get_coords(wrapped, &text_area);
            lv_obj_get_coords(h.root(), &root_area);
            CHECK(text_area.y2 <= root_area.y2);
        } else {
            CHECK(label_text(line) == text);
            // Scrolls, or clips where the animations setting is off: one line either way.
            const lv_label_long_mode_t mode = lv_label_get_long_mode(line);
            CHECK((mode == LV_LABEL_LONG_MODE_SCROLL_CIRCULAR || mode == LV_LABEL_LONG_MODE_CLIP));
        }
    }
}

TEST_CASE_METHOD(DisplayMessageFixture, "display_message: fits_at refuses a box without one line",
                 "[display_message][widget_size]") {
    DisplayMessageWidget widget("display_message");
    CHECK(widget.fits_at(234, 54));
    CHECK(widget.fits_at(70, 64));
    CHECK_FALSE(widget.fits_at(234, 12));
}

TEST_CASE_METHOD(DisplayMessageFixture,
                 "display_message: two copies each draw the verdict of their own box",
                 "[display_message][widget_size][multi_instance]") {
    PanelWidgetHarness<DisplayMessageWidget> strip(test_screen(), "display_message");
    PanelWidgetHarness<DisplayMessageWidget> tall(test_screen(), "display_message:2");
    set_message("Heating bed to 60C, then probing the mesh");
    strip.resize(2, 1, 234, 54);
    tall.resize(2, 2, 234, 113);

    CHECK(subject_int("display_message_widget_multiline") == 0);
    CHECK(subject_int("display_message_2_widget_multiline") == 1);
    CHECK_FALSE(hidden(strip.child("display_message_line")));
    CHECK(hidden(strip.child("display_message_wrapped")));
    CHECK_FALSE(hidden(tall.child("display_message_wrapped")));
    CHECK(hidden(tall.child("display_message_line")));
}
