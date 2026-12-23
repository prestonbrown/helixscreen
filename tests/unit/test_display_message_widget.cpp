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

} // namespace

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
