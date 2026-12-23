// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Which app surfaces hold back a plugin surface, and how the modal stack
// tells tagged (plugin) entries from app ones.

#include "ui_modal.h"
#include "ui_presentation_gate.h"

#include "../lvgl_ui_test_fixture.h"

#include "../catch_amalgamated.hpp"

using helix::ui::app_blocked;

TEST_CASE_METHOD(LVGLUITestFixture, "the modal stack tells tagged, app and exiting entries apart",
                 "[modal][presentation]") {
    auto& stack = ModalStack::instance();
    CHECK_FALSE(stack.has_visible_untagged());
    CHECK(stack.top_visible_tag().empty());

    const auto show = [&](const char* tag) {
        lv_obj_t* modal = Modal::show("print_cancel_confirm_modal");
        REQUIRE(modal != nullptr);
        if (tag) {
            stack.set_tag(stack.backdrop_for(modal), tag);
        }
        return modal;
    };
    show("first-plugin");
    CHECK_FALSE(stack.has_visible_untagged());
    lv_obj_t* app = show(nullptr);
    CHECK(stack.has_visible_untagged());
    CHECK(stack.top_visible_tag() == "first-plugin");

    lv_obj_t* second = show("second-plugin");
    CHECK(stack.top_visible_tag() == "second-plugin");
    stack.mark_exiting(stack.backdrop_for(second));
    CHECK(stack.top_visible_tag() == "first-plugin");

    stack.mark_exiting(stack.backdrop_for(app));
    CHECK_FALSE(stack.has_visible_untagged());
}

TEST_CASE_METHOD(LVGLUITestFixture, "current_app_covers reads the modal stack and external covers",
                 "[modal][presentation]") {
    auto& stack = ModalStack::instance();
    CHECK_FALSE(app_blocked(helix::ui::current_app_covers()));

    stack.add_external_cover();
    CHECK(helix::ui::current_app_covers().external_cover);
    CHECK(stack.has_external_cover());
    stack.remove_external_cover();
    CHECK_FALSE(stack.has_external_cover());

    lv_obj_t* app = Modal::show("print_cancel_confirm_modal");
    REQUIRE(app != nullptr);
    CHECK(helix::ui::current_app_covers().app_modal);
}
