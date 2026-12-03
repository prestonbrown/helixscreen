// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A tap on a dialog's button focuses that button (a click focuses whatever it
// lands on in the input group). Closing the dialog takes its buttons out of the
// group; the focus has to go somewhere that leaves the screen behind as it was.

#include "ui_color_picker_modal.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"

#include <functional>
#include <memory>

#include "../catch_amalgamated.hpp"

namespace {

constexpr int kRows = 20;

/// A scrolled list of focusable rows behind a dialog, as a settings overlay is,
/// with the default input group a hardware keyboard sets up.
class FocusReturnFx : public LVGLUITestFixture {
  public:
    FocusReturnFx() : previous_group_(lv_group_get_default()), group_(lv_group_create()) {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        lv_group_set_default(group_);
        UITest::init(test_screen());
        list = lv_obj_create(test_screen());
        lv_obj_set_size(list, 400, 300);
        lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
        for (int i = 0; i < kRows; ++i) {
            rows[i] = lv_button_create(list);
            lv_obj_set_size(rows[i], 360, 60);
        }
        lv_obj_update_layout(list);
    }
    ~FocusReturnFx() override {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
        UITest::cleanup();
        lv_group_set_default(previous_group_);
        lv_group_delete(group_);
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }

    /// Tap @p obj through the input device, as a finger would. Its screen box, scroll
    /// included: UITest::click() adds up unscrolled positions.
    void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_area_t a;
        lv_obj_get_coords(obj, &a);
        REQUIRE(UITest::click_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2));
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Taps a row near the top of the list, which focuses it. The rows after it run on
    /// past the list's bottom edge, as a settings overlay's do.
    lv_obj_t* tap_a_high_row() {
        lv_obj_t* row = rows[2];
        tap(row);
        REQUIRE(lv_group_get_focused(group_) == row);
        REQUIRE(lv_obj_get_scroll_bottom(list) > 0);
        return row;
    }

    /// Taps a focusable control put in @p dialog, as a color picker's cell or button is,
    /// which moves the focus into the dialog.
    lv_obj_t* focus_inside(lv_obj_t* dialog) {
        REQUIRE(dialog != nullptr);
        lv_obj_t* control = lv_button_create(dialog);
        lv_obj_set_size(control, 80, 40);
        process_lvgl(50);
        REQUIRE(lv_obj_get_group(control) == group_);
        tap(control);
        REQUIRE(lv_group_get_focused(group_) == control);
        return control;
    }

    /// Opens an alert over the list, moves the focus into it, then closes it.
    void open_and_close_alert(const std::function<void()>& while_open = nullptr) {
        lv_obj_t* dialog = helix::ui::modal_alert("Title", "Message");
        focus_inside(dialog);
        if (while_open)
            while_open();
        Modal::hide(dialog);
        process_lvgl(400);
        REQUIRE(ModalStack::instance().top_dialog() == nullptr);
    }

    lv_obj_t* list = nullptr;
    lv_obj_t* rows[kRows] = {};

  private:
    lv_group_t* previous_group_;
    lv_group_t* group_;
};

} // namespace

TEST_CASE_METHOD(FocusReturnFx, "closing a dialog leaves the screen behind it scrolled as it was",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    open_and_close_alert();

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    // Focus goes back to what held it before the dialog, so the keys carry on from there.
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx,
                 "focus goes back without scrolling to a row the screen has scrolled away from",
                 "[modal][focus]") {
    // A dialog the app raises on its own (an error) can open after the user scrolled on
    // past the row that holds the focus.
    lv_obj_t* row = tap_a_high_row();
    lv_obj_scroll_to_y(list, lv_obj_get_scroll_bottom(list), LV_ANIM_OFF);
    lv_obj_update_layout(list);
    const int32_t scrolled = lv_obj_get_scroll_y(list);
    REQUIRE(scrolled > 0);

    open_and_close_alert();

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx,
                 "a dialog whose opener went away leaves no focus and the scroll as it was",
                 "[modal][focus]") {
    lv_obj_t* opener = lv_button_create(test_screen());
    lv_obj_set_size(opener, 100, 40);
    lv_obj_align(opener, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_update_layout(opener);
    tap(opener);
    REQUIRE(lv_group_get_focused(lv_group_get_default()) == opener);
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    open_and_close_alert([opener] { lv_obj_delete(opener); });

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == nullptr);
}

TEST_CASE_METHOD(FocusReturnFx,
                 "a dialog destroyed while it shows leaves the screen behind it scrolled as it was",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    auto picker = std::make_unique<helix::ui::ColorPickerModal>();
    REQUIRE(picker->show_with_color(lv_screen_active(), 0x336699));
    lv_obj_t* control = lv_button_create(picker->dialog());
    lv_obj_set_size(control, 80, 40);
    process_lvgl(50);
    tap(control);
    REQUIRE(lv_group_get_focused(lv_group_get_default()) == control);
    picker.reset();
    process_lvgl(100);

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx, "a dialog from the static factory gives the focus back too",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    lv_obj_t* bare = Modal::show("print_cancel_confirm_modal");
    focus_inside(bare);
    Modal::hide(bare);
    process_lvgl(400);

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx, "stacked dialogs hand the focus back down to the screen",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);
    lv_obj_t* lower = helix::ui::modal_alert("Lower", "Message");
    lv_obj_t* in_lower = focus_inside(lower);
    lv_obj_t* upper = helix::ui::modal_alert("Upper", "Message");
    focus_inside(upper);

    SECTION("the upper one closes first") {
        Modal::hide(upper);
        process_lvgl(400);
        CHECK(lv_group_get_focused(lv_group_get_default()) == in_lower);
        Modal::hide(lower);
    }
    SECTION("the lower one closes first, as a dialog that hands over to the next does") {
        Modal::hide(lower);
        process_lvgl(400);
        Modal::hide(upper);
    }
    process_lvgl(400);

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx, "focus is not given back where a key could not reach it",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    SECTION("its screen closed while the dialog showed") {
        open_and_close_alert([this] { lv_obj_add_flag(list, LV_OBJ_FLAG_HIDDEN); });
        lv_obj_remove_flag(list, LV_OBJ_FLAG_HIDDEN);
    }
    SECTION("it was disabled while the dialog showed") {
        open_and_close_alert([row] { lv_obj_add_state(row, LV_STATE_DISABLED); });
    }

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == nullptr);
}

TEST_CASE_METHOD(FocusReturnFx, "focus is not given back to a text field with its keyboard down",
                 "[modal][focus]") {
    // Its focus would raise the on-screen keyboard again over a screen the user just closed
    // a dialog on.
    lv_obj_t* field = lv_textarea_create(test_screen());
    lv_obj_align(field, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_group_focus_obj(field);
    REQUIRE(lv_group_get_focused(lv_group_get_default()) == field);

    open_and_close_alert();

    CHECK(lv_group_get_focused(lv_group_get_default()) == nullptr);
}
