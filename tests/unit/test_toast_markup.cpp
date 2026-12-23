// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toast_markup.cpp
 * @brief A shown toast in the widget tree: its stack on lv_layer_top(), the
 * text its labels carry, and what its buttons run.
 */

#include "ui_button.h"
#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/toast_manager_test_access.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"

#include <cstdint>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

int g_first = 0;
int g_second = 0;
int g_closed = 0;
void* g_data = nullptr; ///< user data of the last callback that records it

void first_cb(void*) {
    ++g_first;
}
void second_cb(void* data) {
    ++g_second;
    g_data = data;
}
void closed_cb(void* data) {
    ++g_closed;
    g_data = data;
}

void* data_7() {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(7));
}

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

struct ToastMarkupFixture : LVGLUITestFixture {
    ToastMarkupFixture() {
        animations_were_enabled_ =
            helix::DisplaySettingsManager::instance().get_animations_enabled();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);
        g_first = g_second = g_closed = 0;
        g_data = nullptr;
        ToastManagerTestAccess::clear(ToastManager::instance());
        ToastManager::instance().init();
    }
    ~ToastMarkupFixture() override {
        ToastManager::instance().deinit_subjects();
        ToastManagerTestAccess::clear(ToastManager::instance());
        helix::DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
        drain();
    }

    static lv_obj_t* shown(const char* name) {
        drain();
        return lv_obj_find_by_name(lv_layer_top(), name);
    }

    static std::string label_text(const char* name) {
        lv_obj_t* label = lv_obj_find_by_name(lv_layer_top(), name);
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    static void press(const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(lv_layer_top(), name);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        drain();
    }

    static std::string button_label(const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(lv_layer_top(), name);
        REQUIRE(btn != nullptr);
        for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
            lv_obj_t* child = lv_obj_get_child(btn, static_cast<int32_t>(i));
            if (lv_obj_check_type(child, &lv_label_class)) {
                return lv_label_get_text(child);
            }
        }
        return {};
    }

    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(ToastMarkupFixture, "Toast markup: text verbatim, absent parts hidden",
                 "[toast][xml]") {
    // Printer and plugin text can start with '#'; it must not be read as a const.
    ToastManager::instance().show_with_detail(ToastSeverity::ERROR, "#2 extruder jammed",
                                              "#check the gear", 0);
    lv_obj_t* toast = shown("toast_root");
    REQUIRE(toast != nullptr);
    CHECK(label_text("toast_message") == "#2 extruder jammed");
    CHECK(label_text("toast_detail") == "#check the gear");
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(toast, "toast_detail")));

    lv_obj_t* stack = lv_obj_get_parent(toast);
    REQUIRE(stack != nullptr);
    CHECK(lv_obj_get_parent(stack) == lv_layer_top());
    CHECK(lv_obj_get_style_bg_opa(stack, LV_PART_MAIN) == LV_OPA_TRANSP);
    CHECK_FALSE(lv_obj_is_clickable(stack));
    CHECK_FALSE(lv_obj_is_scrollable(stack));

    ToastManager::instance().show(ToastSeverity::SUCCESS, "Saved", 0);
    drain();
    REQUIRE(lv_obj_get_child_count(stack) == 2);
    lv_obj_t* plain = lv_obj_get_child(stack, 1);
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(plain, "toast_detail")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(plain, "toast_action_btn")));
}

TEST_CASE_METHOD(ToastMarkupFixture, "Toast markup: an action button shows its label verbatim",
                 "[toast][xml]") {
    ToastManager::instance().show_with_action(ToastSeverity::WARNING, "Filament runout",
                                              "#2 Resume", first_cb, nullptr, 0);
    REQUIRE(shown("toast_root") != nullptr);
    lv_obj_t* btn = lv_obj_find_by_name(lv_layer_top(), "toast_action_btn");
    REQUIRE(btn != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(btn));
    CHECK(std::string(lv_label_get_text(ui_button_get_label(btn))) == "#2 Resume");
    // With one action the row for two stays hidden.
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(lv_layer_top(), "toast_actions_below")));
    press("toast_action_btn");
    CHECK(g_first == 1);
    CHECK(g_second == 0);
}

TEST_CASE_METHOD(ToastMarkupFixture, "an action toast's second button runs its own callback",
                 "[toast][second-action]") {
    auto& tm = ToastManager::instance();
    const auto show = [&tm] {
        tm.show_with_action(ToastSeverity::SUCCESS, "Lane 2: eSUN PLA", "Undo", first_cb, nullptr,
                            0, nullptr, helix::ToastAction{"Print Label", second_cb, data_7()});
        drain();
        REQUIRE(tm.is_visible());
    };
    show();

    // Both buttons sit on a row under the text, which keeps the toast's width
    // for a one-line headline; the side button hides.
    lv_obj_t* row = lv_obj_find_by_name(lv_layer_top(), "toast_actions_below");
    REQUIRE(row != nullptr);
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(lv_layer_top(), "toast_action_btn")));
    CHECK_FALSE(lv_obj_is_hidden(row));
    CHECK(button_label("toast_action_below_btn") == "Undo");
    CHECK(button_label("toast_action2_btn") == "Print Label");
    lv_obj_t* headline = lv_obj_find_by_name(lv_layer_top(), "toast_message");
    REQUIRE(headline != nullptr);
    CHECK(lv_label_get_long_mode(headline) == LV_LABEL_LONG_MODE_DOTS);

    press("toast_action2_btn");
    CHECK(g_second == 1);
    CHECK(g_data == data_7());
    CHECK(g_first == 0);
    CHECK_FALSE(tm.is_visible());

    // The row's main button runs the main action.
    show();
    press("toast_action_below_btn");
    CHECK(g_first == 1);
    CHECK(g_second == 1);
}

TEST_CASE_METHOD(ToastMarkupFixture, "Toast user close: the X runs the closed callback once",
                 "[toast][user-close]") {
    auto& tm = ToastManager::instance();
    tm.show_with_action(ToastSeverity::WARNING, "seam check", "OK", first_cb, data_7(), 0,
                        closed_cb);
    drain();
    REQUIRE(tm.is_visible());

    lv_obj_t* btn = lv_obj_find_by_name(lv_layer_top(), "toast_close_btn");
    REQUIRE(btn != nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    // Already exiting: no second fire. Deletion is deferred, so the button is still alive.
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    drain(); // the closed callback runs deferred, like the action button's

    CHECK(g_closed == 1);
    CHECK(g_data == data_7());
    CHECK_FALSE(tm.is_visible());
}

TEST_CASE_METHOD(ToastMarkupFixture, "Toast user close: hide() does not run the closed callback",
                 "[toast][user-close]") {
    auto& tm = ToastManager::instance();
    lv_obj_t* host = lv_obj_create(test_screen());

    ToastManagerTestAccess::inject_closeable(tm, lv_obj_create(host), first_cb, data_7(),
                                             closed_cb);
    tm.hide(first_cb, data_7());
    drain();

    CHECK(g_closed == 0);

    lv_obj_delete(host);
    drain();
}
