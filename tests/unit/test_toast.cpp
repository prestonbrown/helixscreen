// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_button.h"
#include "ui_panel_common.h"
#include "ui_row_text.h"
#include "ui_toast_manager.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/toast_manager_test_access.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/src/core/lv_obj_draw_private.h"
#include "lvgl/src/misc/lv_area_private.h"
#include "pending_startup_warnings.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

void action_a(void*) {}

void action_b(void*) {}

int g_unknown_attr_lines = 0;

void unknown_attr_log_cb(lv_log_level_t level, const char* buf) {
    if (level == LV_LOG_LEVEL_WARN &&
        std::string(buf).find("Unknown attribute") != std::string::npos) {
        ++g_unknown_attr_lines;
    }
}

// Counts WARN lines about attributes no XML parser claims while alive — the
// only trace a typo'd attribute name leaves. Same contract as the fan-mark
// counter in test_fan_widgets.cpp: registered for the body only, and
// nullptr (LVGL's default path) restored after.
class ScopedUnknownAttrCounter {
  public:
    ScopedUnknownAttrCounter() {
        g_unknown_attr_lines = 0;
        lv_log_register_print_cb(unknown_attr_log_cb);
    }
    ~ScopedUnknownAttrCounter() {
        lv_log_register_print_cb(nullptr);
    }
    ScopedUnknownAttrCounter(const ScopedUnknownAttrCounter&) = delete;
    ScopedUnknownAttrCounter& operator=(const ScopedUnknownAttrCounter&) = delete;
};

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

/// Makes a second display the default for one scope, then puts the first back.
class ScopedDefaultDisplay {
  public:
    ScopedDefaultDisplay(int32_t w, int32_t h)
        : previous_(lv_display_get_default()), display_(lv_display_create(w, h)) {
        lv_display_set_default(display_);
    }
    ~ScopedDefaultDisplay() {
        lv_display_set_default(previous_);
        lv_display_delete(display_);
    }
    ScopedDefaultDisplay(const ScopedDefaultDisplay&) = delete;
    ScopedDefaultDisplay& operator=(const ScopedDefaultDisplay&) = delete;

  private:
    lv_display_t* previous_;
    lv_display_t* display_;
};

int32_t stack_margin() {
    const char* value = lv_xml_get_const(nullptr, "space_2xl");
    return value ? std::atoi(value) : 24;
}

} // namespace

TEST_CASE("Toast dedupe: only the same live toast folds", "[toast][dedupe]") {
    auto& tm = ToastManager::instance();
    ToastManagerTestAccess::clear(tm);
    const char* busy = "Jog failed: busy";
    ToastManagerTestAccess::inject(tm, ToastSeverity::ERROR, busy, false);
    CHECK(ToastManagerTestAccess::refresh_duplicate(tm, ToastSeverity::ERROR, busy));
    CHECK_FALSE(ToastManagerTestAccess::refresh_duplicate(tm, ToastSeverity::WARNING, busy));
    CHECK_FALSE(ToastManagerTestAccess::refresh_duplicate(tm, ToastSeverity::ERROR, "Other error"));

    ToastManagerTestAccess::clear(tm);
    ToastManagerTestAccess::inject(tm, ToastSeverity::ERROR, busy, /*exiting=*/true);
    CHECK_FALSE(ToastManagerTestAccess::refresh_duplicate(tm, ToastSeverity::ERROR, busy));

    // An action toast folds only into the same action on the same target.
    ToastManagerTestAccess::clear(tm);
    const char* ask = "Same spool in Gate 5?";
    int lane_5 = 5;
    int lane_6 = 6;
    ToastManagerTestAccess::inject_action(tm, ToastSeverity::INFO, ask, action_a, &lane_5);
    const auto folds = [&](void (*action)(void*), void* target) {
        return ToastManagerTestAccess::refresh_action_duplicate(tm, ToastSeverity::INFO, ask,
                                                                action, target);
    };
    CHECK(folds(action_a, &lane_5));
    CHECK_FALSE(folds(action_a, &lane_6));
    CHECK_FALSE(folds(action_b, &lane_5));
    // A plain toast never absorbs an action toast's message.
    CHECK_FALSE(ToastManagerTestAccess::refresh_duplicate(tm, ToastSeverity::INFO, ask));
    ToastManagerTestAccess::clear(tm);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Toast lifecycle: a button resolves to its toast, a stranger to none",
                 "[toast][lifecycle]") {
    auto& tm = ToastManager::instance();
    ToastManagerTestAccess::clear(tm);

    lv_obj_t* stack = lv_obj_create(lv_layer_top());
    lv_obj_t* toast = lv_obj_create(stack);
    lv_obj_t* action_btn = lv_obj_create(toast);
    lv_obj_t* outsider = lv_obj_create(lv_layer_top());
    ToastManagerTestAccess::inject_widget(tm, toast, ToastSeverity::ERROR, "Switched printers");

    const auto found = [&tm](lv_obj_t* node) {
        auto it = ToastManagerTestAccess::find_owning_toast(tm, node);
        return it == ToastManagerTestAccess::list_end(tm) ? nullptr : it->widget;
    };
    CHECK(found(action_btn) == toast);
    CHECK(found(toast) == toast); // the close-button walk starts at the root
    CHECK(found(outsider) == nullptr);
    CHECK(found(lv_obj_create(outsider)) == nullptr);
    CHECK(found(nullptr) == nullptr);

    // Erased from the list while the widget lives on, as after a printer switch.
    ToastManagerTestAccess::clear(tm);
    CHECK(found(action_btn) == nullptr);

    lv_obj_delete(stack);
    lv_obj_delete(outsider);
}

// The toast is built the way ToastManager builds one, into a stack sized and
// anchored like its own, so the redraw can be measured without its animation.
TEST_CASE_METHOD(LVGLUITestFixture, "A new toast redraws only the area it ends up in",
                 "[toast][xml]") {
    lv_obj_t* stack = lv_obj_create(lv_layer_top());
    lv_obj_set_flex_flow(stack, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(stack, 0, LV_PART_MAIN);
    lv_obj_set_size(stack, 460, LV_SIZE_CONTENT);
    lv_obj_align(stack, LV_ALIGN_TOP_RIGHT, -24, 24);
    lv_refr_now(nullptr);

    std::vector<lv_area_t> invalidated;
    lv_display_t* disp = lv_display_get_default();
    const lv_event_cb_t record = [](lv_event_t* e) {
        static_cast<std::vector<lv_area_t>*>(lv_event_get_user_data(e))
            ->push_back(*static_cast<lv_area_t*>(lv_event_get_param(e)));
    };
    lv_display_add_event_cb(disp, record, LV_EVENT_INVALIDATE_AREA, &invalidated);

    lv_obj_t* toast =
        helix::ui::create_xml_laid_out(stack, "toast_notification", nullptr, [](lv_obj_t* t) {
            helix::ui::set_row_label_text(
                t, "toast_message",
                "Showing the 50 newest files. See more in the printer's web UI.");
        });
    REQUIRE(toast != nullptr);
    lv_obj_update_layout(stack);
    lv_display_remove_event_cb_with_user_data(disp, record, &invalidated);

    // What the toast draws, its shadow included.
    lv_area_t drawn;
    lv_obj_get_coords(toast, &drawn);
    lv_area_increase(&drawn, lv_obj_get_ext_draw_size(toast), lv_obj_get_ext_draw_size(toast));
    CHECK(lv_area_get_height(&drawn) < 200);
    REQUIRE_FALSE(invalidated.empty());
    for (const lv_area_t& a : invalidated) {
        INFO(a.x1 << "," << a.y1 << "-" << a.x2 << "," << a.y2);
        CHECK(lv_area_is_in(&a, &drawn, 0));
    }

    lv_obj_delete(stack);
}

// A toast shown before init() waits in PendingStartupWarnings for the drain
// that follows init(), rather than being built before init() has registered
// its close-button callback and teardown. The component is registered here,
// so a toast built anyway would be visible.
TEST_CASE_METHOD(LVGLUITestFixture, "ToastManager queues a toast shown before init()", "[toast]") {
    auto& tm = ToastManager::instance();
    REQUIRE_FALSE(tm.is_initialized());

    tm.show_with_detail(ToastSeverity::WARNING, "before init", "detail line", 4000);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(tm.is_visible());

    std::vector<std::string> queued;
    helix::PendingStartupWarnings::instance().drain(
        [&queued](helix::PendingStartupWarnings::Severity sev, const std::string& m, uint32_t d) {
            CHECK(sev == helix::PendingStartupWarnings::Severity::WARNING);
            CHECK(d == 4000);
            queued.push_back(m);
        });
    CHECK(queued == std::vector<std::string>{"before init - detail line"});

    tm.init();
    tm.show(ToastSeverity::INFO, "after init", 4000);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(tm.is_visible());

    tm.deinit_subjects();
}

// A shown toast in the widget tree: its stack on lv_layer_top(), the
// text its labels carry, and what its buttons run.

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

TEST_CASE_METHOD(ToastMarkupFixture, "Newer toasts never push a sticky action toast out",
                 "[toast][2448]") {
    auto& tm = ToastManager::instance();
    tm.show_with_action(ToastSeverity::WARNING, "Parked fault", "Details", first_cb, nullptr, 0);
    drain();
    // Well past the stack's cap.
    for (int i = 0; i < 12; ++i) {
        const std::string text = "Notice " + std::to_string(i);
        tm.show(ToastSeverity::INFO, text.c_str(), 5000);
        drain();
    }
    lv_obj_t* btn = lv_obj_find_by_name(lv_layer_top(), "toast_action_btn");
    REQUIRE(btn != nullptr);
    press("toast_action_btn");
    CHECK(g_first == 1);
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

// The toast stack never outgrows a narrow (portrait) screen.
//
// Its width comes from a breakpoint table calibrated for landscape. On a portrait
// screen the cramped axis is the width, and the table's widest entries would run
// off the left edge of a 320 px display.

TEST_CASE_METHOD(LVGLUITestFixture, "toast stack: a portrait screen clamps the stack to its width",
                 "[toast][layout]") {
    auto& tm = ToastManager::instance();
    ToastManagerTestAccess::clear(tm);

    int32_t clamped = 0;
    int32_t margin = 0;
    {
        ScopedDefaultDisplay narrow(320, 480);
        margin = stack_margin();
        ToastManagerTestAccess::ensure_stack_container(tm);
        lv_obj_t* stack = ToastManagerTestAccess::stack(tm);
        REQUIRE(stack != nullptr);
        lv_obj_update_layout(stack);
        clamped = lv_obj_get_width(stack);
    }
    CHECK(clamped == 320 - 2 * margin);

    // The landscape display keeps its table width.
    ToastManagerTestAccess::ensure_stack_container(tm);
    lv_obj_t* stack = ToastManagerTestAccess::stack(tm);
    REQUIRE(stack != nullptr);
    lv_obj_update_layout(stack);
    CHECK(lv_obj_get_width(stack) > 320 - 2 * margin);

    helix::ui::UpdateQueue::instance().drain();
}
