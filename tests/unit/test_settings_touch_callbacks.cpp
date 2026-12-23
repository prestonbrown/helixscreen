// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Touch & Input page's controls act on the setting they show. These tests build
// the page the way the overlay does (callbacks registered, then the XML) and drive
// each one.

#include "ui_modal.h"
#include "ui_panel_settings.h"
#include "ui_settings_touch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "input_settings_manager.h"
#include "input_settings_test_helpers.h"
#include "settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct TouchCallbacksFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;

    TouchCallbacksFixture() {
        SettingsManager::instance().init_subjects();
        helix_test::reset_input_settings_to_defaults();
        get_global_settings_panel().init_subjects();
        helix::settings::get_touch_settings_overlay().init_subjects();
        helix::settings::get_touch_settings_overlay().register_callbacks();
        root_ =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "settings_touch_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }

    ~TouchCallbacksFixture() override {
        dismiss_restart_prompt();
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        helix::ui::UpdateQueue::instance().drain();
        helix::settings::get_touch_settings_overlay().deinit_subjects();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* part(const char* row, const char* name) {
        lv_obj_t* r = lv_obj_find_by_name(root_, row);
        REQUIRE(r != nullptr);
        lv_obj_t* p = lv_obj_find_by_name(r, name);
        REQUIRE(p != nullptr);
        return p;
    }

    void set_toggle(const char* row, bool on) {
        lv_obj_t* toggle = part(row, "toggle");
        if (on) {
            lv_obj_add_state(toggle, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(toggle, LV_STATE_CHECKED);
        }
        lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Drag a slider row to @p value and release it, which is when it commits.
    void release_slider(const char* row, int value) {
        lv_obj_t* slider = part(row, "slider");
        lv_slider_set_value(slider, value, LV_ANIM_OFF);
        lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::string slider_label(const char* row) {
        return lv_label_get_text(part(row, "value_label"));
    }

    bool restart_prompt_up() {
        return ModalStack::instance().top_dialog() != nullptr;
    }

    /// Answer the restart prompt with "Later" so the panel's handle is released.
    void dismiss_restart_prompt() {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        if (!dialog) {
            return;
        }
        if (lv_obj_t* later = lv_obj_find_by_name(dialog, "btn_secondary")) {
            lv_obj_send_event(later, LV_EVENT_CLICKED, nullptr);
        }
        helix::ui::UpdateQueue::instance().drain();
        ModalStack::instance().clear();
    }
};

} // namespace

TEST_CASE_METHOD(TouchCallbacksFixture, "Touch page: each toggle drives its setting",
                 "[settings][touch_callbacks]") {
    struct Toggle {
        const char* row;
        bool (*get)();
        bool asks_restart;
    };
    static constexpr Toggle kToggles[] = {
        {"row_debug_touches",
         [] { return helix::InputSettingsManager::instance().get_debug_touches(); }, false},
        {"row_home_edit_mode",
         [] { return helix::InputSettingsManager::instance().get_home_edit_mode_enabled(); },
         false},
        {"row_scroll_guard",
         [] { return helix::InputSettingsManager::instance().get_scroll_guard(); }, true},
        {"row_page_scroll_buttons",
         [] { return DisplaySettingsManager::instance().get_page_scroll_buttons(); }, false},
        {"row_hide_keyboard_with_hardware",
         [] { return DisplaySettingsManager::instance().get_hide_keyboard_with_hardware(); },
         false},
    };
    for (const Toggle& t : kToggles) {
        CAPTURE(t.row);
        const bool before = t.get();
        for (bool on : {!before, before}) {
            set_toggle(t.row, on);
            CHECK(t.get() == on);
            CHECK(restart_prompt_up() == t.asks_restart);
            dismiss_restart_prompt();
        }
    }
}

TEST_CASE_METHOD(TouchCallbacksFixture, "Touch page: the number pad dropdown drives the setting",
                 "[settings][touch_callbacks][keypad_layout]") {
    lv_obj_t* dropdown = part("row_keypad_layout", "dropdown");
    REQUIRE(lv_dropdown_get_selected(dropdown) ==
            static_cast<uint32_t>(helix::KeypadLayout::PHONE));

    lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(helix::KeypadLayout::CALCULATOR));
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(helix::InputSettingsManager::instance().get_keypad_layout() ==
          helix::KeypadLayout::CALCULATOR);
    CHECK_FALSE(restart_prompt_up());
}

TEST_CASE_METHOD(TouchCallbacksFixture, "Touch page: each slider applies live without a restart",
                 "[settings][touch_callbacks]") {
    struct Slider {
        const char* row;
        int released;
        int set_elsewhere;
        int (*get)();
        void (*set)(int);
    };
    static constexpr Slider kSliders[] = {
        {"row_scroll_limit", 15, 4,
         [] { return helix::InputSettingsManager::instance().get_scroll_limit(); },
         [](int v) { helix::InputSettingsManager::instance().set_scroll_limit(v); }},
        {"row_long_press_time", 700, 500,
         [] { return helix::InputSettingsManager::instance().get_long_press_time(); },
         [](int v) { helix::InputSettingsManager::instance().set_long_press_time(v); }},
    };
    for (const Slider& sl : kSliders) {
        CAPTURE(sl.row);
        release_slider(sl.row, sl.released);
        CHECK(sl.get() == sl.released);
        CHECK(slider_label(sl.row) == std::to_string(sl.released));
        CHECK_FALSE(restart_prompt_up());

        // The readout binds the setting, so a change made anywhere else shows too.
        sl.set(sl.set_elsewhere);
        CHECK(slider_label(sl.row) == std::to_string(sl.set_elsewhere));
    }
}
