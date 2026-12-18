// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toast_stack_width.cpp
 * @brief The toast stack never outgrows a narrow (portrait) screen.
 *
 * Its width comes from a breakpoint table calibrated for landscape. On a portrait
 * screen the cramped axis is the width, and the table's widest entries would run
 * off the left edge of a 320 px display.
 */

#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/toast_manager_test_access.h"
#include "core/update_queue.h"

#include <cstdlib>

#include "../catch_amalgamated.hpp"

namespace {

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
